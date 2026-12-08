#!/usr/bin/env python3
"""Eight-key gzip handoff probe for the frozen Hogan production tuple.

Run inside the frozen production image. It is evidence collection, not a
BlobDB-compression experiment.
"""
import argparse
import gzip
import hashlib
import http.client
import importlib.util
import json
import pathlib
import signal
import subprocess
import sys
import traceback
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("qualification_payload", HERE / "payload.py")
payload = importlib.util.module_from_spec(spec)
spec.loader.exec_module(payload)
spec = importlib.util.spec_from_file_location("qualification_origin", HERE / "origin.py")
origin_base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(origin_base)

p = argparse.ArgumentParser()
p.add_argument("--out", required=True, type=pathlib.Path)
p.add_argument("--prefix", required=True, type=pathlib.Path)
p.add_argument("--lib-dir", required=True, type=pathlib.Path)
p.add_argument("--verifier", required=True, type=pathlib.Path)
p.add_argument("--ram", default="512M")
p.add_argument("--disk", default="4G")
p.add_argument("--instance", required=True, type=pathlib.Path)
a = p.parse_args()
if a.out.exists():
    raise SystemExit("refusing to overwrite probe evidence")
a.out.mkdir(parents=True)

origin_count = 0
origin_lock = threading.Lock()


class Origin(origin_base.OriginHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        global origin_count
        try:
            key = int(self.path.rsplit("/", 1)[1])
        except (IndexError, ValueError):
            self.send_error(404)
            return
        if key not in range(8):
            self.send_error(404)
            return
        raw, encoded = payload.payload(key, 0)
        with origin_lock:
            origin_count += 1
        self.send_response(200)
        self.send_header("Content-Encoding", "gzip")
        self.send_header("Vary", "Accept-Encoding")
        self.send_header("X-Cache-Tags", "site,broad,k%d" % key)
        self.send_header("X-Origin-Version", "0")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)


def request(key, accept_encoding):
    c = http.client.HTTPConnection("127.0.0.1", 18080, timeout=30)
    c.request("GET", "/o/%d" % key, headers={"Accept-Encoding": accept_encoding})
    r = c.getresponse()
    body, headers, status = r.read(), {k.lower(): v for k, v in r.getheaders()}, r.status
    c.close()
    return status, headers, body


def cli(*words):
    return subprocess.run([str(a.prefix / "bin/vinyladm"), "-n", str(instance), *words], text=True, capture_output=True, timeout=60, check=True)


def stats():
    r = subprocess.run([str(a.prefix / "bin/vinylstat"), "-n", str(instance), "-1"], text=True, capture_output=True, timeout=30, check=True)
    return {x[0]: int(x[1]) for line in r.stdout.splitlines() if len(x := line.split()) > 1 and x[1].isdigit()}


origin = origin_base.OriginServer(("127.0.0.1", 18081), Origin)
threading.Thread(target=origin.serve_forever, daemon=True).start()
db, instance = a.out / "db", a.instance
vcl = a.out / "load.vcl"
vcl.write_text('''vcl 4.1;
import hogan from "%s/libvmod_hogan.so";
backend origin { .host = "127.0.0.1"; .port = "18081"; }
sub vcl_recv { if (!hogan.ready("hogan")) { return (synth(503)); } }
sub vcl_backend_fetch { hogan.begin_fetch("hogan"); }
sub vcl_backend_response { set beresp.ttl = 1h; }
sub vcl_hit { if (hogan.stale()) { return (restart); } }
sub vcl_deliver { if (!hogan.ready("hogan") || hogan.stale()) { return (restart); } set resp.http.X-Hogan-ID = hogan.object_id(); }
''' % a.lib_dir)
cmd = [str(a.prefix / "sbin/vinyld"), "-F", "-jnone", "-n", str(instance), "-a", "127.0.0.1:18080", "-f", str(vcl), "-E", str(a.lib_dir / "libhogan.so"), "-s", "hogan=hogan,%s,%s,disk=%s,tags=X-Cache-Tags,sst_index=fixed,readiness=required" % (db, a.ram, a.disk)]
manifest = dict(command=cmd, payload_sha256=hashlib.sha256((HERE / "payload.py").read_bytes()).hexdigest(), origin_sha256=hashlib.sha256((HERE / "origin.py").read_bytes()).hexdigest(), probe_sha256=hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest(), libhogan_sha256=hashlib.sha256((a.lib_dir / "libhogan.so").read_bytes()).hexdigest(), vinyld_sha256=hashlib.sha256((a.prefix / "sbin/vinyld").read_bytes()).hexdigest(), vmod_sha256=hashlib.sha256((a.lib_dir / "libvmod_hogan.so").read_bytes()).hexdigest())
(a.out / "manifest.json").write_text(json.dumps(manifest, indent=2))
(a.out / "effective-options.txt").write_text(cmd[cmd.index("-s") + 1] + "\n")
cache = subprocess.Popen(cmd, stdout=(a.out / "vinyld.log").open("w"), stderr=subprocess.STDOUT)

try:
    for _ in range(120):
        if cache.poll() is not None:
            raise RuntimeError("cache child exited during startup")
        try:
            initial = stats()
        except subprocess.CalledProcessError:
            time.sleep(.25)
            continue
        if initial.get("HOGAN.hogan.g_objects", -1) == 0 and initial.get("HOGAN.hogan.g_tag_history_high", -1) == 0 and initial.get("HOGAN.hogan.g_tag_startup_unready", 0) == 1 and initial.get("HOGAN.hogan.c_tag_cleanup_sweep", 0) >= 1:
            break
        time.sleep(.25)
    else:
        raise RuntimeError("empty required-readiness store did not reach its initial witness")
    (a.out / "initial-stats.json").write_text(json.dumps(initial, indent=2))
    probe = a.out / "probe.vcl"
    probe.write_text('''vcl 4.1;
import std;
import hogan from "%s/libvmod_hogan.so";
backend none none;
sub vcl_init { std.log("HoganIncarnation:" + hogan.incarnation("hogan")); }
''' % a.lib_dir)
    cli("vcl.load", "probe", str(probe))
    vsl = subprocess.run([str(a.prefix / "bin/vinyllog"), "-n", str(instance), "-d", "-g", "raw", "-i", "VCL_Log"], text=True, capture_output=True, timeout=60, check=True).stdout
    nonces = [line.split("HoganIncarnation:", 1)[1].strip() for line in vsl.splitlines() if "HoganIncarnation:" in line]
    if not nonces or len(nonces[-1]) != 32:
        raise RuntimeError("read-only readiness nonce missing")
    nonce = nonces[-1]
    (a.out / "readiness-vsl.log").write_text(vsl)
    ready = a.out / "ready.vcl"
    ready.write_text(vcl.read_text().replace('import hogan', 'import std;\nimport hogan').replace("sub vcl_recv", 'sub vcl_init { if (hogan.reconcile("hogan", "%s")) { std.log("HoganReconciled"); } }\nsub vcl_recv' % nonce))
    cli("vcl.load", "ready", str(ready)); cli("vcl.use", "ready")
    if stats().get("HOGAN.hogan.g_tag_startup_unready", 1) != 0:
        raise RuntimeError("literal readiness assertion did not release empty store")
    rows = []
    for key in range(8):
        raw, encoded = payload.payload(key, 0)
        for accept in ("gzip", "identity"):
            status, headers, body = request(key, accept)
            if status != 200 or headers.get("x-hogan-id") in (None, "0"):
                raise RuntimeError("missing HTTP object witness")
            decoded = gzip.decompress(body) if headers.get("content-encoding") == "gzip" else body
            if headers.get("x-origin-version") != "0" or set(headers.get("x-cache-tags", "").split(",")) != {"site", "broad", "k%d" % key}:
                raise RuntimeError("origin version or tag header changed")
            if decoded != raw:
                raise RuntimeError("decoded payload mismatch")
            if accept == "gzip" and (headers.get("content-encoding") != "gzip" or body != encoded): raise RuntimeError("gzip wire representation differs")
            if accept == "identity" and (headers.get("content-encoding") is not None or body != raw): raise RuntimeError("identity representation differs")
            rows.append(dict(key=key, accept_encoding=accept, status=status, object_id=headers["x-hogan-id"], origin_version=headers.get("x-origin-version"), wire_bytes=len(body), wire_sha256=hashlib.sha256(body).hexdigest(), decoded_bytes=len(decoded), decoded_sha256=hashlib.sha256(decoded).hexdigest(), expected_gzip_bytes=len(encoded), expected_gzip_sha256=hashlib.sha256(encoded).hexdigest()))
    (a.out / "requests.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
    if origin_count != 8 or any(rows[2*k]['object_id'] != rows[2*k+1]['object_id'] for k in range(8)):
        raise RuntimeError("unexpected origin count for eight Vary variants")
    with (a.out / "requests.jsonl").open("w") as f:
        for row in rows:
            f.write(json.dumps(row) + "\n")
    for _ in range(100):
        persisted = stats()
        if persisted.get("HOGAN.hogan.c_persist", 0) == 8 and persisted.get("HOGAN.hogan.c_tag_save", 0) == 8 and persisted.get("HOGAN.hogan.g_queue_items", 1) == 0 and persisted.get("HOGAN.hogan.g_tag_pending_bytes", 1) == 0:
            break
        time.sleep(.1)
    else:
        raise RuntimeError("eight bodies not durably persisted")
    for name in ("c_persist_fail", "c_write_fail", "c_tag_purge_fail", "c_tag_cleanup_error", "g_tag_uncertain"):
        if persisted.get("HOGAN.hogan." + name, -1) != 0:
            raise RuntimeError("failure observer " + name)
    (a.out / "persisted-stats.json").write_text(json.dumps(persisted, indent=2))
    cache.send_signal(signal.SIGTERM); cache.wait(timeout=120)
    if cache.returncode != 0: raise RuntimeError("cache did not stop cleanly")
    audit_spec = importlib.util.spec_from_file_location("cleanup_audit", a.verifier)
    audit = importlib.util.module_from_spec(audit_spec); audit_spec.loader.exec_module(audit)
    store = audit.Store(db)
    try:
        body_rows = []
        for key, value in store.rows("body"):
            if len(key) != 8 or len(value) < 56:
                raise RuntimeError("malformed stored body")
            headers, esi = int.from_bytes(value[8:12], "little"), int.from_bytes(value[12:16], "little")
            body = value[56 + headers + esi:]
            body_rows.append(dict(object_id=int.from_bytes(key, "big"), stored_body_bytes=len(body), stored_body_sha256=hashlib.sha256(body).hexdigest()))
        expected_ids = {int(row["object_id"]) for row in rows}
        if {row["object_id"] for row in body_rows} != expected_ids or len(body_rows) != 8:
            raise RuntimeError("stopped store IDs do not match HTTP witnesses")
        fixed = {int.from_bytes(k, "big"): audit.fixed_record(v)[0] for k, v in store.rows("fixed")}
        for row in body_rows:
            if fixed.get(row["object_id"]) != row["stored_body_bytes"]:
                raise RuntimeError("fixed/body length mismatch")
            matching = [r for r in rows if int(r["object_id"]) == row["object_id"]]
            if row["stored_body_sha256"] not in {r["wire_sha256"] for r in matching} | {r["decoded_sha256"] for r in matching}:
                raise RuntimeError("stored bytes match neither wire nor decoded witness")
        evidence = dict(identity=store.identity(), space=store.space(), stored_bodies=body_rows, requests=rows, origin_count=origin_count)
    finally:
        store.close_all()
    (a.out / "stopped-store.json").write_text(json.dumps(evidence, indent=2))
except BaseException:
    (a.out / "failure.txt").write_text(traceback.format_exc())
    raise
finally:
    origin.shutdown()
    if cache.poll() is None:
        cache.send_signal(signal.SIGTERM)
        cache.wait(timeout=120)
