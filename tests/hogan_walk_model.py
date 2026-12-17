#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Randomised model test of tag purges and the walker, for hogan_walk_model.vtc.

    hogan_walk_model.py serve PORTFILE
    hogan_walk_model.py drive HOST PORT ORIGIN_PORT INSTANCE MANAGER_PID DIR walk=MODE

serve runs the origin. Every key has a version that only grows; a body is
"<path>|<version>|" and padding, and carries the key's tags.

drive runs one seed after another: HOGAN_WALK_MODEL_SEEDS names them
("5", "1-40" or "3 9 12"; default "1 2"). vtest keeps a run's whole VSL in
its -b buffer and aborts after about 100 seeds, so longer ranges go
through scripts/docker-test-walker-model.sh, which splits them.

Each seed starts on an empty store and plays a sequence of events drawn from the seed alone: GETs, some
read slowly; origin changes; purges of a tag carried by every key, by
half, by a few, or by none, some followed by a spare purge so that the
purge under test is not the newest entry; walker passes, some held at a
pause point while other events run; held saves; write outages; bursts of
new keys past objects=; then a clean restart, more events, an unclean
write-failure stop (half the time with the writer held and a pass just run),
and more events.
Timing still varies from run to run, so a failing seed shows the event
sequence that failed, not a guaranteed repeat.

The oracle, for every 200 response to a GET that began after a purge of
one of the object's tags was acknowledged:
  - the body's version is not older than the key's version when that
    purge was sent (the origin changes every carrier before each purge);
  - the object's ID is above that purge's generation, which a test build
    shows in g_test_purge_generation. The driver sends one purge at a
    time and reads the gauge as soon as the purge is acknowledged. A
    probe object is also fetched just before each purge, so that a fetch
    draws its ID close below the generation.
Requests that began before the acknowledgement are not checked.

Each seed ends with a line "MODEL seed=N ... violations=V [...]"; the
bracket holds seconds spent per step (fresh store, phases p0-p2, drains,
stop, start) and GET latency percentiles, to see where a slow seed went.
HOGAN_WALK_MODEL_REPORT names a file that gets every MODEL line as well;
HOGAN_WALK_MODEL_DEBUG=1 prints each seed's full history and slowest GETs.
"""

import http.client
import http.server
import json
import os
import random
import re
import signal
import socket
import socketserver
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

NKEYS = 16
NARROW = 4
BIG = 300 * 1024
SMALL = 2 * 1024
PHASE_EVENTS = 70
POINTS = ("snapshot", "started", "kill", "scanned", "synced", "written",
          "retired")


def key_tags(seed, idx):
    """A key's tags, fixed for the seed."""
    tags = ["all", "n%d" % (idx % NARROW)]
    if idx % 2 == 0:
        tags.append("half")
    if random.Random(seed * 1000 + idx).random() < 0.3:
        tags.append("m%d" % (idx % 3))
    return tags


def serve(portfile):
    versions = {}
    lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.0"

        def do_POST(self):
            # /bump/<path...>: the key's version grows by one.
            path = self.path[len("/bump"):]
            with lock:
                versions[path] = versions.get(path, 1) + 1
                v = versions[path]
            body = str(v).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            path = self.path
            m = re.match(r"^/s(\d+)/(k|b)(\d+)$", path)
            with lock:
                v = versions.setdefault(path, 1)
            if m:
                seed, kind, idx = int(m.group(1)), m.group(2), int(m.group(3))
                if kind == "k":
                    tags = key_tags(seed, idx)
                    size = BIG if idx % 5 == 0 else SMALL
                else:
                    tags = ["all", "burst"]
                    size = SMALL
                # Slow answers let fetches straddle purges and passes.
                h = (idx * 31 + v * 17 + seed) % 11
                if h == 0:
                    time.sleep(0.3)
                elif h < 3:
                    time.sleep(0.04)
            else:
                tags, size = [], 64
            head = ("%s|%d|" % (path, v)).encode()
            body = head + b"x" * max(0, size - len(head))
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            if tags:
                self.send_header("X-Cache-Tags", ", ".join(tags))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        request_queue_size = 1024

        def get_request(self):
            conn, addr = super().get_request()
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return conn, addr

    server = Server(("127.0.0.1", 0), Handler)
    with open(portfile + ".tmp", "w") as out:
        out.write(str(server.server_address[1]) + "\n")
    os.replace(portfile + ".tmp", portfile)
    server.serve_forever()


def parse_seeds(text):
    seeds = []
    for part in text.replace(",", " ").split():
        if "-" in part:
            a, b = part.split("-", 1)
            seeds.extend(range(int(a), int(b) + 1))
        else:
            seeds.append(int(part))
    return seeds


def events_for(seed):
    """The whole sequence of events of a seed, drawn before any is played."""
    rng = random.Random(seed)
    phases = []
    burst = 0
    for phase in range(3):
        ev = []
        for _ in range(PHASE_EVENTS):
            r = rng.random()
            if r < 0.36:
                ev.append(("get", rng.randrange(NKEYS)))
            elif r < 0.38:
                ev.append(("slowget", rng.randrange(0, NKEYS, 5)))
            elif r < 0.42:
                ev.append(("getb", rng.randrange(max(1, burst))))
            elif r < 0.54:
                t = rng.random()
                if t < 0.12:
                    tag = "all"
                elif t < 0.30:
                    tag = "half"
                elif t < 0.40:
                    tag = "none"
                elif t < 0.50:
                    tag = "burst"
                elif t < 0.65:
                    tag = "m%d" % rng.randrange(3)
                else:
                    tag = "n%d" % rng.randrange(NARROW)
                ev.append(("purge", tag, rng.random() < 0.5, rng.random() < 0.3))
            elif r < 0.58:
                ev.append(("bump", rng.randrange(NKEYS)))
            elif r < 0.76:
                if rng.random() < 0.45:
                    ev.append(("pass", rng.choice(POINTS),
                               rng.randrange(1, 6)))
                else:
                    ev.append(("pass", None, 0))
            elif r < 0.79:
                ev.append(("savehold", rng.randrange(1, 5)))
            elif r < 0.81:
                ev.append(("outage", rng.randrange(1, 4)))
            elif r < 0.85:
                n = rng.randrange(6, 16)
                ev.append(("burst", burst, n))
                burst += n
            else:
                ev.append(("sleep", rng.choice((0.005, 0.02, 0.05, 0.1))))
        phases.append(ev)
    kill_held = rng.random() < 0.5
    return phases, kill_held


class Failure(Exception):
    pass


def say(line):
    """Prints a line, and appends it to HOGAN_WALK_MODEL_REPORT if set, so
    that a long run keeps its results without vinyltest -v."""
    print(line, flush=True)
    report = os.environ.get("HOGAN_WALK_MODEL_REPORT")
    if report:
        with open(report, "a") as f:
            f.write(line + "\n")


class Driver:
    def __init__(self, host, port, origin_port, instance, tmpdir, walk):
        self.host, self.port = host, port
        self.origin_port = origin_port
        self.instance, self.tmpdir, self.walk = instance, tmpdir, walk
        self.trim = os.environ.get("HOGAN_MODEL_TRIM", "0") == "1"
        self.passes = walk != "off"
        self.now = os.path.join(tmpdir, "now")
        self.gate = os.path.join(tmpdir, "gate")
        self.files = {"save": os.path.join(tmpdir, "save"),
                      "wfail": os.path.join(tmpdir, "wfail"),
                      "wgate": os.path.join(tmpdir, "wgate")}
        self.totals = {}

    # --- plumbing

    def t(self):
        return time.monotonic()

    def http(self, method, path, headers=None, slow=False):
        conn = http.client.HTTPConnection(self.host, self.port, timeout=60)
        conn.connect()
        if slow:
            conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        conn.request(method, path, headers=headers or {})
        resp = conn.getresponse()
        if slow:
            chunks = []
            while True:
                c = resp.read(32768)
                if not c:
                    break
                chunks.append(c)
                time.sleep(0.02)
            body = b"".join(chunks)
        else:
            body = resp.read()
        result = (resp.status, body, resp.getheader("X-Hogan-ID"),
                  resp.getheader("X-Cache-Tags"))
        conn.close()
        return result

    def origin(self, path):
        conn = http.client.HTTPConnection("127.0.0.1", self.origin_port,
                                          timeout=10)
        conn.request("POST", "/bump" + path)
        r = conn.getresponse()
        v = int(r.read())
        conn.close()
        return v

    def adm(self, *args):
        return subprocess.run(["vinyladm", "-n", self.instance] + list(args),
                              capture_output=True, text=True, timeout=60)

    def stat(self, names):
        out = subprocess.run(["vinylstat", "-n", self.instance, "-1"],
                             capture_output=True, text=True, timeout=30).stdout
        vals = {}
        for line in out.splitlines():
            f = line.split()
            if len(f) >= 2 and f[0].startswith("HOGAN.hogan."):
                vals[f[0][len("HOGAN.hogan."):]] = int(f[1])
        return {n: vals.get(n, 0) for n in names}

    def child_pid(self):
        r = subprocess.run(["pgrep", "-P", str(self.mgr_pid)],
                           capture_output=True, text=True)
        pids = [int(p) for p in r.stdout.split()]
        if not pids:
            raise Failure("no child process")
        return pids[0]

    def wait_ready(self):
        deadline = self.t() + 60
        while self.t() < deadline:
            try:
                if self.stat(["g_loaded"])["g_loaded"] == 1:
                    st, _, _, _ = self.http("GET", "/ready")
                    if st == 200:
                        return
            except (OSError, http.client.HTTPException):
                pass
            time.sleep(0.05)
        raise Failure("cache did not become ready")

    def wait_stopped(self):
        deadline = self.t() + 60
        while self.t() < deadline:
            if "stopped" in self.adm("status").stdout:
                return
            time.sleep(0.05)
        raise Failure("child did not stop")

    def clear_files(self):
        for p in list(self.files.values()) + [self.now, self.now + ".done"]:
            if os.path.exists(p):
                os.unlink(p)
        if os.path.isdir(self.gate):
            for f in os.listdir(self.gate):
                os.unlink(os.path.join(self.gate, f))
        else:
            os.makedirs(self.gate)

    def counters(self):
        c = self.stat(["c_walk_pass", "c_walk_retired", "c_walk_killed",
                       "c_walk_stopped", "c_persist_fail", "c_tag_reject",
                       "g_tag_history_floor", "c_walk_retired_late",
                       "c_tag_purge_complete",
                       # They show that the events the seed draws
                       # (evictions to stubs, reloads, cap pressure,
                       # outages) happen at all. scripts/walker_model.py
                       # requires evictions and reloads in every batch.
                       "c_evict", "c_reload", "c_cap_nuke_objects",
                       "c_write_fail",
                       # scripts/walker_model.py requires rebuilds of the
                       # history table in every batch, too.
                       "c_tag_history_rebuild"])
        if not self.trim and c["g_tag_history_floor"] != 0:
            raise Failure("the history floor moved to %d" %
                          c["g_tag_history_floor"])
        if self.trim:
            self.seed_tot["g_tag_history_floor"] = max(
                self.seed_tot.get("g_tag_history_floor", 0),
                c["g_tag_history_floor"])
        for k, v in c.items():
            if k.startswith("c_"):
                self.seed_tot[k] = self.seed_tot.get(k, 0) + v

    # --- one seed

    def log(self, kind, *args):
        self.history.append((self.t(), kind) + args)

    def get(self, path, slow=False):
        start = self.t()
        try:
            st, body, oid, tags = self.http("GET", path, slow=slow)
        except (OSError, http.client.HTTPException) as e:
            self.log("get-error", path, str(e))
            return
        end = self.t()
        version = None
        m = re.match(rb"^([^|]*)\|(\d+)\|", body)
        if st == 200 and m and m.group(1).decode() == path:
            version = int(m.group(2))
        with self.lock:
            result = {
                "path": path, "start": start, "end": end, "status": st,
                "version": version, "oid": int(oid) if oid else None,
                "tags": [t.strip() for t in tags.split(",")] if tags else [],
                "slow": slow, "phase": self.phase}
            self.responses.append(result)
            self.log("resp", path, st, version, oid)
        return result

    def purge(self, tag, n, with_spare):
        t0 = self.t()
        try:
            self.purge_one(tag, n, with_spare)
        finally:
            self.stats["purge"] = self.stats.get("purge", 0) + self.t() - t0

    def purge_one(self, tag, n, with_spare):
        with self.lock:
            carriers = [p for p, tags in self.keys.items() if tag in tags]
        need = {}
        for p in carriers:
            need[p] = self.origin(p)
            self.log("bump", p, need[p])
        probe = None
        try:
            st, _, oid, _ = self.http("GET", "/s%d/probe/%d" %
                                      (self.seed, n))
            if st == 200 and oid:
                probe = int(oid)
        except (OSError, http.client.HTTPException):
            pass
        for spare in ((False, True) if with_spare else (False,)):
            t = tag if not spare else "spare%d" % n
            for _ in range(200):
                try:
                    st, _, _, _ = self.http("PURGE", "/", {"X-Purge-Tag": t})
                except (OSError, http.client.HTTPException):
                    st = None
                if st == 200:
                    break
                self.stats["purge503"] = self.stats.get("purge503", 0) + 1
                time.sleep(0.05)
            else:
                raise Failure("purge of %s not acknowledged" % t)
            if not spare:
                ack = self.t()
                # This thread sends every purge, one at a time, so the
                # gauge holds this one's generation until the spare.
                gen = self.stat(["g_test_purge_generation"])[
                    "g_test_purge_generation"]
                if gen == 0:
                    raise Failure("no generation for the purge of %s" % tag)
                with self.lock:
                    self.purges.append({"tag": tag, "ack": ack,
                                        "need": need, "probe": probe,
                                        "gen": gen, "n": n})
                self.log("purge-ack", tag, probe, gen)

    def pass_done(self, timeout):
        deadline = self.t() + timeout
        while self.t() < deadline:
            if not os.path.exists(self.now) and \
                    os.path.exists(self.now + ".done"):
                return True
            time.sleep(0.01)
        return False

    def release_gates(self):
        for f in os.listdir(self.gate):
            if not f.endswith(".held"):
                os.unlink(os.path.join(self.gate, f))

    def drain(self):
        """Ends everything in flight: held gates, holds, requests, purges
        and the pass under way."""
        self.release_gates()
        for k in ("save", "wfail", "wgate"):
            if os.path.exists(self.files[k]):
                os.unlink(self.files[k])
        self.holds = []
        t = self.t()
        for f in self.futures:
            f.result()
        self.futures = []
        self.stats["dget"] = self.stats.get("dget", 0) + self.t() - t
        t = self.t()
        for f in self.pfutures:
            f.result()
        self.pfutures = []
        self.stats["dpurge"] = self.stats.get("dpurge", 0) + self.t() - t
        if self.pass_running and not self.pass_done(30):
            raise Failure("a walker pass did not end")
        self.pass_running = False
        # A batch the writer is still retrying when the store stops is
        # given up, and counted in c_persist_fail.
        deadline = self.t() + 30
        while self.stat(["g_write_failing"])["g_write_failing"] != 0:
            if self.t() > deadline:
                raise Failure("the writer is still failing")
            time.sleep(0.02)

    def play(self, events):
        for ev in events:
            # Holds end after their count of events.
            keep = []
            for h in self.holds:
                h[1] -= 1
                if h[1] > 0:
                    keep.append(h)
                elif os.path.exists(h[0]):
                    os.unlink(h[0])
            self.holds = keep
            if self.pass_running and self.pass_done(0):
                self.pass_running = False
            kind = ev[0]
            self.log("event", *ev)
            if kind in ("get", "slowget"):
                p = "/s%d/k%d" % (self.seed, ev[1])
                self.futures.append(self.pool.submit(self.get, p,
                                                     kind == "slowget"))
            elif kind == "getb":
                p = "/s%d/b%d" % (self.seed, ev[1])
                if p in self.keys:
                    self.futures.append(self.pool.submit(self.get, p))
            elif kind == "burst":
                for i in range(ev[1], ev[1] + ev[2]):
                    p = "/s%d/b%d" % (self.seed, i)
                    with self.lock:
                        self.keys[p] = ["all", "burst"]
                    self.futures.append(self.pool.submit(self.get, p))
            elif kind == "purge":
                self.npurge += 1
                f = self.purger.submit(self.purge, ev[1], self.npurge, ev[3])
                self.pfutures.append(f)
                if ev[2] and not self.gate_held():
                    f.result()
            elif kind == "bump":
                p = "/s%d/k%d" % (self.seed, ev[1])
                self.log("bump", p, self.origin(p))
            elif kind == "pass":
                if not self.passes or self.pass_running:
                    continue
                if os.path.exists(self.now + ".done"):
                    os.unlink(self.now + ".done")
                if ev[1] is not None:
                    g = os.path.join(self.gate, ev[1])
                    open(g, "w").close()
                    self.holds.append([g, ev[2]])
                open(self.now, "w").close()
                self.pass_running = True
                self.npass += 1
            elif kind == "savehold":
                open(self.files["save"], "w").close()
                self.holds.append([self.files["save"], ev[1]])
            elif kind == "outage":
                open(self.files["wfail"], "w").close()
                self.holds.append([self.files["wfail"], ev[1]])
            elif kind == "sleep":
                time.sleep(ev[1])
            # Purges and fetches wait while a gate holds tag_order_mtx; a
            # little time lets them pile up behind it.
            time.sleep(0.003)

    def gate_held(self):
        return any(os.path.dirname(h[0]) == self.gate for h in self.holds)

    def restart(self, kill):
        t = self.t()
        self.drain()
        self.timing.append(("drain", self.t() - t))
        self.counters()
        t = self.t()
        if kill:
            if self.kill_held and self.passes:
                # A pass whose fence cannot be written, then an unclean stop:
                # every delete it could rely on is still unwritten.
                open(self.files["wgate"], "w").close()
                if os.path.exists(self.now + ".done"):
                    os.unlink(self.now + ".done")
                open(self.now, "w").close()
                self.npass += 1
                if not self.pass_done(30):
                    raise Failure("the pass before the unclean stop did not end")
            self.log("kill9")
            open(self.files["wfail"], "w").close()
            if os.path.exists(self.files["wgate"]):
                os.unlink(self.files["wgate"])
            r = self.adm("stop")
            if r.returncode != 0:
                raise Failure("stop failed: %s" % r.stdout)
            self.wait_stopped()
        else:
            self.log("stop")
            r = self.adm("stop")
            if r.returncode != 0:
                raise Failure("stop failed: %s" % r.stdout)
        self.timing.append(("down", self.t() - t))
        t = self.t()
        self.clear_files()
        r = self.adm("start")
        if r.returncode != 0:
            raise Failure("start failed: %s" % r.stdout)
        self.wait_ready()
        self.timing.append(("up", self.t() - t))
        self.log("started")

    def fresh_store(self):
        r = self.adm("stop")
        if r.returncode != 0 and "stopped" not in self.adm("status").stdout:
            raise Failure("stop failed: %s" % r.stdout)
        self.wait_stopped()
        db = os.path.join(self.tmpdir, "hogan.db")
        subprocess.run(["rm", "-rf", db])
        self.clear_files()
        r = self.adm("start")
        if r.returncode != 0:
            raise Failure("start failed: %s" % r.stdout)
        self.wait_ready()

    def force_trim(self, witness):
        """Make a floor invalidate one cached object, then prove its reload.

        The witness has no tags: it makes this check exercise the floor itself,
        rather than an entry-specific invalidation that happens to agree.
        """
        old = self.get(witness)
        if old is None or old["status"] != 200 or old["oid"] is None:
            raise Failure("the trim witness did not enter the cache")
        before = self.stat(["g_tag_history_floor"])["g_tag_history_floor"]
        first = len(self.purges)
        for n in range(9):
            self.purge_one("model-trim-%d-%d-%d" %
                           (self.seed, self.trim_round, n),
                           10000 + 10 * self.trim_round + n, False)
        ack = self.purges[-1]["ack"]
        deadline = self.t() + 10
        floor = before
        while self.t() < deadline:
            floor = self.stat(["g_tag_history_floor"])["g_tag_history_floor"]
            if floor > before:
                break
            time.sleep(0.02)
        if floor <= before:
            raise Failure("the forced trim did not advance the history floor")
        self.floors.append({"ack": ack, "floor": floor,
                            "tag": "floor %d" % floor})
        self.log("trim-floor", floor, old["oid"], witness)
        new = self.get(witness)
        if new is None or new["status"] != 200 or new["oid"] is None or \
                new["oid"] <= floor:
            raise Failure("the trim witness was not reloaded above floor %d" %
                          floor)
        # These synthetic purges cannot share a response tag. Keep the
        # oracle's normal tag checks focused on the generated workload.
        del self.purges[first:]
        self.trim_round += 1

    def run_seed(self, seed):
        self.seed = seed
        self.history, self.responses, self.purges = [], [], []
        self.floors = []
        self.futures, self.pfutures, self.holds = [], [], []
        self.lock = threading.Lock()
        self.pass_running = False
        self.npurge = self.npass = 0
        self.trim_round = 0
        self.seed_tot = {}
        self.keys = {"/s%d/k%d" % (seed, i): key_tags(seed, i)
                     for i in range(NKEYS)}
        phases, self.kill_held = events_for(seed)
        self.timing = []
        self.stats = {}
        self.phase = -1
        t = self.t()
        self.fresh_store()
        self.timing.append(("fresh", self.t() - t))
        self.pool = ThreadPoolExecutor(6)
        self.purger = ThreadPoolExecutor(1)
        try:
            if self.trim:
                self.force_trim("/s%d/trim-prelude" % seed)
            for self.phase, events in enumerate(phases):
                t = self.t()
                self.play(events)
                self.timing.append(("p%d" % self.phase, self.t() - t))
                t = self.t()
                if self.phase == 0:
                    self.restart(kill=False)
                    if self.trim:
                        self.force_trim("/s%d/trim-between" % seed)
                elif self.phase == 1:
                    self.restart(kill=True)
                self.timing.append(("r%d" % self.phase, self.t() - t))
            self.drain()
            self.counters()
            # fresh_store() gives each seed a new database, so this proves
            # this seed itself advanced the floor rather than inheriting it
            # across either restart.
            if self.trim and self.seed_tot.get("g_tag_history_floor", 0) == 0:
                raise Failure("the history floor did not move")
        finally:
            self.release_gates()
            for p in self.files.values():
                if os.path.exists(p):
                    os.unlink(p)
            self.pool.shutdown(wait=True)
            self.purger.shutdown(wait=True)
        if os.environ.get("HOGAN_WALK_MODEL_DEBUG"):
            t0 = self.history[0][0]
            for h in self.history:
                say("  %8.3f %s" % (h[0] - t0, " ".join(str(x) for x in h[1:])))
            for r in sorted(self.responses, key=lambda r: r["start"] - r["end"])[:5]:
                say("  slow %.3f-%.3f %s" % (r["start"] - t0, r["end"] - t0, r["path"]))
        lat = sorted(r["end"] - r["start"] for r in self.responses)
        if lat:
            self.stats["get50"] = lat[len(lat) // 2]
            self.stats["get90"] = lat[len(lat) * 9 // 10]
            self.stats["getmax"] = lat[-1]
        return self.check()

    # --- the oracle

    def check(self):
        bad = []
        checked = 0
        for r in self.responses:
            if r["status"] != 200 or r["version"] is None:
                continue
            for p in self.purges:
                if p["ack"] >= r["start"] or p["tag"] not in r["tags"]:
                    continue
                checked += 1
                need = p["need"].get(r["path"])
                if need is not None and r["version"] < need:
                    bad.append((r, p, "version %d is older than %d, the "
                                "version when the purge was sent" %
                                (r["version"], need)))
                if r["oid"] is not None and r["oid"] <= p["gen"]:
                    bad.append((r, p, "object ID %d is not above %d, the "
                                "purge's generation" % (r["oid"], p["gen"])))
            for floor in self.floors:
                if floor["ack"] >= r["start"] or r["oid"] is None:
                    continue
                checked += 1
                if r["oid"] < floor["floor"]:
                    bad.append((r, floor, "object ID %d is below history "
                                "floor %d" % (r["oid"], floor["floor"])))
        return bad, checked

    def show(self, seed, bad):
        r, p, why = bad[0]
        say("MODEL FAIL seed=%d walk=%s: GET %s began %.3f s after the "
              "purge of %s was acknowledged: %s" %
              (seed, self.walk, r["path"], r["start"] - p["ack"], p["tag"],
               why))
        say("  response: %s" % json.dumps(r))
        t0 = self.history[0][0] if self.history else 0
        lines = []
        for h in self.history:
            kind = h[1]
            text = " ".join(str(x) for x in h[2:])
            if r["path"] in text or kind in ("kill9", "stop", "started") or \
                    (kind == "purge-ack" and h[2] == p["tag"]) or \
                    (kind == "event" and h[2] in ("pass", "outage",
                                                  "savehold")) or \
                    (kind == "event" and h[2] == "purge" and
                     h[3] == p["tag"]):
                lines.append("  %8.3f %s %s" % (h[0] - t0, kind, text))
        for line in lines[-60:]:
            say(line)
        say("  %d other violations in this seed" % (len(bad) - 1))


def drive(host, port, origin_port, instance, mgr_pid, workdir, walk):
    d = Driver(host, port, origin_port, instance, workdir, walk)
    d.mgr_pid = mgr_pid
    seeds = parse_seeds(os.environ.get("HOGAN_WALK_MODEL_SEEDS", "1 2"))
    if not seeds:
        return
    tot = {}
    failed = []
    for seed in seeds:
        t0 = time.monotonic()
        try:
            bad, checked = d.run_seed(seed)
        except Failure as e:
            say("MODEL ERROR seed=%d walk=%s: %s" % (seed, walk, e))
            sys.exit(2)
        for k, v in d.seed_tot.items():
            tot[k] = tot.get(k, 0) + v
        say("MODEL seed=%d walk=%s %.1fs responses=%d checks=%d purges=%d "
            "passes=%d retired=%d killed=%d stopped=%d violations=%d [%s]" %
            (seed, walk, time.monotonic() - t0, len(d.responses), checked,
             d.npurge, d.npass, d.seed_tot.get("c_walk_retired", 0),
             d.seed_tot.get("c_walk_killed", 0),
             d.seed_tot.get("c_walk_stopped", 0), len(bad),
             " ".join("%s=%.1f" % x for x in d.timing +
                      sorted(d.stats.items()))))
        if bad:
            d.show(seed, bad)
            failed.append(seed)
            if os.environ.get("HOGAN_WALK_MODEL_FIRST", "1") == "1":
                break
    say("MODEL total walk=%s seeds=%d failed=%s %s" %
          (walk, len(seeds), failed or "none", json.dumps(tot)))
    if failed:
        sys.exit(1)
    if walk == "on" and tot.get("c_walk_retired", 0) == 0:
        say("MODEL no entry was retired")
        sys.exit(1)
    if walk == "off" and tot.get("c_walk_pass", 0) != 0:
        say("MODEL walk=off made passes")
        sys.exit(1)


if __name__ == "__main__":
    if sys.argv[1] == "serve":
        serve(sys.argv[2])
    else:
        drive(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5],
              int(sys.argv[6]), sys.argv[7], sys.argv[8].split("=", 1)[1])
