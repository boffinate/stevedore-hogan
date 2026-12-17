#!/usr/bin/env python3
"""External HTTP witness for the loader's rejected-record delete batches."""

import hashlib
import http.client
import importlib.util
import json
from pathlib import Path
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
    header = {"type": "checkpoint", "store": STORE, **identity,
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
    print(json.dumps(report, sort_keys=True))
    states = report.get("ledger_states", {})
    if (not report["ok"] or report["valid_primaries"] != 600 or report["invalidated_primaries"] != 0 or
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
