#!/usr/bin/env python3
"""External HTTP witness for the loader's rejected-record delete batches."""

import hashlib
import http.client
import importlib.util
import io
import json
from pathlib import Path
import struct
import sys


COUNT = 600
TAG = "drop"
STORE = "restore-delete-batch"


def request(host, port, key, body):
    connection = http.client.HTTPConnection(host, port, timeout=20)
    try:
        connection.request("GET", "/o/%d" % key)
        response = connection.getresponse()
        value = response.read()
        oid = int(response.getheader("X-Hogan-ID", "0"))
        if (response.status != 200 or value != body.encode() or oid <= 0 or
                response.getheader("X-Obj") != "/o/%d" % key):
            raise RuntimeError("bad HTTP witness for key %d" % key)
        return oid
    finally:
        connection.close()


def row(oid, key, version, state):
    return {"id": oid, "state": state, "version": version,
            "body_sha256": hashlib.sha256(version.encode()).hexdigest(),
            "tags": [TAG if key & 1 else "keep"]}


def load(path):
    return json.loads(path.read_text())


def fill(host, port, path):
    old = []
    for key in range(COUNT):
        oid = request(host, port, key, "resident-v0")
        if oid != key + 1:
            raise RuntimeError("initial IDs are not the known sequential reservations")
        old.append(row(oid, key, "resident-v0", "retained"))
    path.write_text(json.dumps({"old": old, "new": [], "generation": COUNT + 1}) + "\n")


def check(host, port, path):
    evidence = load(path)
    old = evidence["old"]
    new = []
    seen = {item["id"] for item in old}
    for key in range(COUNT):
        expected = "resident-v1" if key & 1 else "resident-v0"
        oid = request(host, port, key, expected)
        if key & 1:
            if oid <= evidence["generation"] or oid in seen:
                raise RuntimeError("refetched odd key did not receive a fresh reservation")
            old[key]["state"] = "deleted"
            new.append(row(oid, key, "resident-v1", "retained"))
            seen.add(oid)
        elif oid != old[key]["id"]:
            raise RuntimeError("even survivor did not retain its HTTP ID")
    if len(new) != COUNT // 2:
        raise RuntimeError("wrong replacement count")
    evidence["new"] = new
    path.write_text(json.dumps(evidence) + "\n")


def wal_batches(path):
    # A WriteBatch can cross a 32 KiB block boundary even when its three
    # tombstones per object would otherwise fit in a single physical record.
    partial = None
    with path.open("rb") as wal:
        for block in iter(lambda: wal.read(32768), b""):
            pos = 0
            while pos < len(block):
                if len(block) - pos < 7 or block[pos:pos + 7] == bytes(7):
                    if any(block[pos:]):
                        raise ValueError(f"invalid WAL padding in {path}")
                    break
                _, size, kind = struct.unpack_from("<IHB", block, pos)
                pos += 7
                end = pos + size
                if end > len(block):
                    raise ValueError(f"truncated WAL fragment in {path}")
                piece = block[pos:end]
                pos = end
                if kind == 1 and partial is None:
                    yield piece
                elif kind == 2 and partial is None:
                    partial = bytearray(piece)
                elif kind in (3, 4) and partial is not None:
                    partial.extend(piece)
                    if kind == 4:
                        yield bytes(partial)
                        partial = None
                else:
                    raise ValueError(f"unexpected WAL fragment {kind} in {path}")
    if partial is not None:
        raise ValueError(f"unfinished WAL batch in {path}")


def varint(stream):
    number = 0
    for shift in range(0, 35, 7):
        byte = stream.read(1)
        if not byte:
            break
        number |= (byte[0] & 127) << shift
        if byte[0] < 128:
            return number
    raise ValueError("invalid WriteBatch varint")


def field(stream):
    size = varint(stream)
    value = stream.read(size)
    if len(value) != size:
        raise ValueError("truncated WriteBatch field")
    return value


def primary_deletes(batch):
    stream = io.BytesIO(batch)
    sequence, count = struct.unpack("<QI", stream.read(12))
    deleted = {}
    for _ in range(count):
        # The fixture writes default/CF variants of delete, put and range
        # delete. RocksDB can group a concurrent metadata put with the loader.
        kind = stream.read(1)
        if kind not in (b"\x00", b"\x01", b"\x04", b"\x05", b"\x0e", b"\x0f"):
            raise ValueError(f"unsupported WriteBatch operation {kind!r}")
        cf = varint(stream) if kind in (b"\x04", b"\x05", b"\x0e") else 0
        key = field(stream)
        if kind in (b"\x01", b"\x05", b"\x0e", b"\x0f"):
            field(stream)
        if kind == b"\x04" and cf in (1, 2, 3):
            if len(key) != 8:
                raise ValueError("invalid primary DeleteCF key")
            deleted.setdefault(int.from_bytes(key, "big"), []).append(cf)
    if stream.read(1):
        raise ValueError("unexpected bytes after WriteBatch operations")
    if any(sorted(families) != [1, 2, 3] for families in deleted.values()):
        raise ValueError("a primary delete did not contain exactly meta, fixed and body tombstones")
    return sequence, sorted(deleted)


def check_delete_batches(database, objects):
    expected = sorted(row["id"] for row in objects if row["state"] == "deleted")
    if expected != list(range(2, COUNT + 1, 2)):
        raise ValueError("expected exactly the original odd-key reservations")
    groups = []
    for path in sorted(database.glob("*.log")):
        if not path.stem.isdecimal():
            continue
        for batch in wal_batches(path):
            sequence, ids = primary_deletes(batch)
            if ids:
                groups.append({"wal": path.name, "sequence": sequence, "ids": ids})
    if [group["ids"] for group in groups] != [expected[:256], expected[256:]]:
        sizes = [len(group["ids"]) for group in groups]
        raise ValueError(f"expected exact 256-ID and 44-ID restore batches, observed sizes {sizes}")
    return groups


def audit(database, witness, ledger):
    evidence = load(witness)
    objects = evidence["old"] + evidence["new"]
    if (len(objects) != 900 or sum(item["state"] == "retained" for item in objects) != 600 or
            sum(item["state"] == "deleted" for item in objects) != 300):
        raise RuntimeError("HTTP ledger has the wrong final states")
    spec = importlib.util.spec_from_file_location("audit", Path(__file__).resolve().parents[1] / "tools/hogan_cleanup_verify.py")
    verify = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(verify)
    store = verify.Store(database)
    try:
        identity = store.identity()
    finally:
        store.close_all()
    header = {"type": "checkpoint", "store": STORE, **identity, "index_enabled": True,
              "floor": 0, "high": evidence["generation"], "boundary": "covered",
              "witness": hashlib.sha256(witness.read_bytes()).hexdigest()}
    with ledger.open("w") as output:
        for item in [header, {"type": "generation", "tag": TAG, "generation": evidence["generation"]}, *objects]:
            output.write(json.dumps(item) + "\n")
    store = verify.Store(database)
    try:
        report = verify.audit(store, ledger, STORE)
    finally:
        store.close_all()
    report["restore_delete_batches"] = check_delete_batches(database, objects)
    print(json.dumps(report, sort_keys=True))
    memberships = report.get("memberships", {})
    states = report.get("ledger_states", {})
    if (not report["ok"] or report["valid_primaries"] != 600 or report["invalidated_primaries"] != 0 or
            memberships.get("tag_objects") != 600 or memberships.get("object_tags") != 600 or
            states.get("retained") != 600 or states.get("deleted") != 300):
        raise RuntimeError("stopped store differs from the exact HTTP ledger")


def main():
    mode = sys.argv[1]
    if mode == "fill":
        fill(sys.argv[2], int(sys.argv[3]), Path(sys.argv[4]))
    elif mode == "check":
        check(sys.argv[2], int(sys.argv[3]), Path(sys.argv[4]))
    elif mode == "audit":
        audit(Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4]))
    else:
        raise SystemExit("usage: fill|check|audit")


if __name__ == "__main__":
    main()
