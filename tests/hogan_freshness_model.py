#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Bounded freshness reference model and controllable origin for a Hogan VTC."""
from collections import OrderedDict
import http.client
import http.server
import json
import os
import socketserver
import sys
import threading


EVENTS = 19
INITIAL = {
    "a": ["a-1", ["alpha", "shared"]],
    "b": ["b-1", ["beta", "shared", "four"]],
    "c": ["c-1", ["keep", "three"]],
    "d": ["d-1", ["keep", "four"]],
}


def serve(portfile, statefile):
    state = {key: [value, tags] for key, (value, tags) in INITIAL.items()}
    count = {"origin": 0}
    lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            _, _, key, version = self.path.split("/", 3)
            with lock:
                state[key][0] = version
            self.send_response(204)
            self.end_headers()

        def do_GET(self):
            key = self.path.lstrip("/")
            with lock:
                value, tags = state[key]
                count["origin"] += 1
            body = value.encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("X-Cache-Tags", ", ".join(tags))
            self.send_header("X-Origin-Version", value)
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    server = Server(("127.0.0.1", 0), Handler)
    with open(portfile + ".tmp", "w") as out:
        out.write(str(server.server_address[1]) + "\n")
    os.replace(portfile + ".tmp", portfile)
    try:
        server.serve_forever()
    finally:
        with open(statefile, "w") as out:
            json.dump({"origin_requests": count["origin"]}, out)


def drive(host, port, origin_port, output):
    model = {key: {"version": value, "tags": set(tags), "model_id": None,
                   "observed_id": None}
             for key, (value, tags) in INITIAL.items()}
    history, floor, trace, ids = OrderedDict(), 0, [], set()
    next_id, last_observed = 1, 0

    def request(method, path, headers=None):
        conn = http.client.HTTPConnection(host, port, timeout=10)
        conn.request(method, "/" + path, headers=headers or {})
        response = conn.getresponse()
        body = response.read().decode()
        result = (response.status, body, response.getheader("X-Hogan-ID"))
        conn.close()
        return result

    def get(key):
        nonlocal next_id, last_observed
        status, body, oid = request("GET", key)
        expected = model[key]["version"]
        if status != 200 or body != expected or not oid or int(oid) <= 0:
            raise RuntimeError("model mismatch %s: %s %r %r" %
                               (key, status, body, oid))
        oid = int(oid)
        if model[key]["observed_id"] is not None and model[key]["observed_id"] != oid:
            raise RuntimeError("cache hit changed object ID for %s" % key)
        if model[key]["observed_id"] is None:
            if oid in ids:
                raise RuntimeError("object ID reused: %d" % oid)
            if oid <= last_observed:
                raise RuntimeError("object IDs did not increase")
            ids.add(oid)
            last_observed = oid
            model[key]["observed_id"] = oid
            model[key]["model_id"] = next_id
            next_id += 1
        trace.append(["get", key, expected, oid, model[key]["model_id"]])

    def purge(tag):
        nonlocal floor, next_id
        status, _, _ = request("PURGE", "purge", {"X-Purge-Tag": tag})
        if status != 200:
            raise RuntimeError("purge %s was not acknowledged" % tag)
        generation = next_id
        next_id += 1
        history[tag] = generation
        if len(history) > 2:
            _, floor = history.popitem(last=False)
            for item in model.values():
                if item["model_id"] is not None and item["model_id"] < floor:
                    item["model_id"] = item["observed_id"] = None
        for item in model.values():
            if tag in item["tags"]:
                item["model_id"] = item["observed_id"] = None
        trace.append(["purge", tag, generation, floor])

    def mutate(key, version):
        conn = http.client.HTTPConnection("127.0.0.1", origin_port, timeout=10)
        conn.request("POST", "/control/%s/%s" % (key, version))
        if conn.getresponse().status != 204:
            raise RuntimeError("origin mutation failed")
        conn.close()
        model[key]["version"] = version
        trace.append(["mutate", key, version])

    for key in ("a", "b", "c", "d"):
        get(key)
    purge("alpha")
    get("a")
    get("c")
    purge("alpha")
    mutate("a", "a-2")
    purge("alpha")
    get("a")
    mutate("b", "b-2")
    purge("beta")
    get("b")
    for tag in ("floor-1", "floor-2", "floor-3"):
        purge(tag)
    get("c")
    get("d")
    if len(trace) != EVENTS or len(ids) != 9:
        raise RuntimeError("frozen scenario drift")
    with open(output, "w") as out:
        json.dump({"events": trace, "ids": sorted(ids),
                   "expected_origin_requests": 9}, out)


if __name__ == "__main__":
    if sys.argv[1] == "serve":
        serve(sys.argv[2], sys.argv[3])
    else:
        drive(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5])
