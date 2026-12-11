#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Runs tests/hogan_walk_model.vtc over a range of seeds, inside the build
container; called by scripts/docker-test-walker-model.sh.

The VTC has one block per vinyl instance: v1 with kills, v2 with
test_walk_nokill=1. A run keeps the block it needs, sets walk= to the mode
asked for (dropping the test_walk_* options for walk=off, which refuses
them), and splits the seeds among parallel vinyltest processes. A batch
that passes the oracle but never evicted an object to a stub, reloaded
one or rebuilt the history table fails.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import walker_mutants as wm  # noqa: E402

MODEL = "hogan_walk_model.vtc"


def seeds_of(text):
    out = []
    for part in text.replace(",", " ").split():
        if "-" in part:
            a, b = part.split("-", 1)
            out.extend(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def variant(walk, kills, trim):
    with open(os.path.join(wm.HOGAN, "tests", MODEL)) as f:
        lines = f.readlines()
    drop = "v2" if kills else "v1"
    out, skipping = [], False
    for line in lines:
        if line.startswith("vinyl %s -jail" % drop):
            skipping = True
        if not skipping:
            out.append(line)
        if skipping and line.startswith("vinyl %s -expectexit" % drop):
            skipping = False
    text = "".join(out).replace("walk=on", "walk=" + walk)
    if trim:
        text = text.replace("tag_history=100000", "tag_history=8")
    if walk == "off":
        text = re.sub(r",test_walk_[a-z_]+=[^,\"]*", "", text)
    return text


def ensure_build(name):
    out = os.path.join(wm.BUILD, name, "out")
    # The stamp ties a build to the source and the mutant it was made from;
    # without it a change to src/ would go on being tested against an old
    # library.
    if os.path.exists(os.path.join(out, "libhogan.so")) and wm.stamp_ok(name):
        return out
    d = wm.copy_source(name)
    if name != "baseline":
        err = wm.mutate(name, d)
        if err:
            sys.exit("%s: %s" % (name, err))
    os.makedirs(os.path.join(wm.BUILD, name, "log"), exist_ok=True)
    if not wm.build(d, os.path.join(wm.BUILD, name, "log")):
        sys.exit("%s: build failed" % name)
    wm.write_stamp(name)
    return out


def unexercised(totals, trim):
    """A batch must evict objects to stubs and reload them, or the seeds
    have not tried the walker against stubs at all, and must rebuild the
    history table, or they have not tried hit checks and passes across a
    rebuild. Single seeds may do none of it."""
    sums = {}
    for line in totals:
        for k, v in json.loads(line[line.index("{"):]).items():
            sums[k] = sums.get(k, 0) + v
    missing = [k for k in ("c_evict", "c_reload", "c_tag_history_rebuild")
               if sums.get(k, 0) == 0]
    if trim and sums.get("g_tag_history_floor", 0) == 0:
        missing.append("g_tag_history_floor")
    if missing:
        return "FAILED: no %s in the batch" % " or ".join(missing)
    return "passed"


# vtest keeps the VSL of a run in a buffer of -b bytes and aborts when it
# is full, after about 100 seeds; a vinyltest run gets at most this many.
BATCH = 40


def run_chunk(lib, tdir, chunk, log_path):
    rc, model, first, t0 = 0, [], "", time.time()
    for i in range(0, len(chunk), BATCH):
        r = run_batch(lib, tdir, chunk[i:i + BATCH],
                      "%s.%d.log" % (log_path[:-len(".log")], i // BATCH))
        model += r[1]
        if r[0] != 0:
            rc, first = r[0], first or r[2]
            if os.environ.get("HOGAN_MODEL_FIRST", "1") == "1":
                break
    return rc, model, first, time.time() - t0


def run_batch(lib, tdir, chunk, log_path):
    env = dict(os.environ)
    s = " ".join(str(x) for x in chunk)
    env["HOGAN_WALK_MODEL_SEEDS"] = s
    env["HOGAN_WALK_MODEL_NOKILL_SEEDS"] = s
    env["HOGAN_WALK_MODEL_FIRST"] = os.environ.get("HOGAN_MODEL_FIRST", "1")
    report = log_path[:-len(".log")] + ".model"
    if os.path.exists(report):
        os.unlink(report)
    env["HOGAN_WALK_MODEL_REPORT"] = report
    # Without -v: vinyltest still prints the whole log of a failing run.
    with open(log_path, "w") as f:
        r = subprocess.run(
            ["vinyltest", "-k", "-l", "-b", "128M", "-j1",
             "-t", str(120 + 60 * len(chunk)),
             "-Dlibhogan=%s/libhogan.so" % lib,
             "-Dvmodhogan=%s/libvmod_hogan.so" % lib,
             "-Drocksdb=" + os.environ["ROCKSDB"], MODEL],
            cwd=tdir, env=env, stdout=f, stderr=subprocess.STDOUT)
    with open(log_path, errors="replace") as f:
        text = f.read()
    model = []
    if os.path.exists(report):
        with open(report) as f:
            model = [line.rstrip("\n") for line in f
                     if line.startswith("MODEL ")]
    return r.returncode, model, wm.first_failure(text)


def main():
    seeds = seeds_of(os.environ.get("HOGAN_MODEL_SEEDS", "1-20"))
    jobs = int(os.environ.get("HOGAN_MODEL_JOBS", "3"))
    walk = os.environ.get("HOGAN_MODEL_WALK", "on")
    kills = os.environ.get("HOGAN_MODEL_KILLS", "1") == "1"
    trim = os.environ.get("HOGAN_MODEL_TRIM", "0") == "1"
    builds = os.environ.get("HOGAN_MODEL_BUILDS", "baseline").split()
    results = os.path.join(wm.HOGAN, os.environ.get(
        "HOGAN_MODEL_OUT", ".work/walker-gate/model"))
    os.makedirs(results, exist_ok=True)
    tag = "walk-%s-%s%s" % (walk, "kills" if kills else "nokill",
                              "-trim" if trim else "")
    # Per run: several runs at once must not share or delete one copy, and
    # the PID is the same in every container.
    tdir = os.path.join(wm.ROOT, "model-tests", "%s.%s" % (tag, os.urandom(4).hex()))
    shutil.rmtree(tdir, ignore_errors=True)
    shutil.copytree(os.path.join(wm.HOGAN, "tests"), tdir)
    with open(os.path.join(tdir, MODEL), "w") as f:
        f.write(variant(walk, kills, trim))
    chunks = [seeds[i::jobs] for i in range(jobs) if seeds[i::jobs]]
    status = 0
    summary = []
    for b in builds:
        lib = ensure_build(b)
        t0 = time.time()
        with ThreadPoolExecutor(len(chunks)) as ex:
            futs = [ex.submit(run_chunk, lib, tdir, c,
                              os.path.join(results, "%s.%s.%d.log" %
                                           (b, tag, i)))
                    for i, c in enumerate(chunks)]
            res = [f.result() for f in futs]
        done = [int(m.group(1)) for _, model, _, _ in res for line in model
                for m in [re.match(r"MODEL seed=(\d+) ", line)] if m]
        fails = [line for _, model, _, _ in res for line in model
                 if line.startswith("MODEL FAIL") or
                 line.startswith("MODEL ERROR") or
                 line.startswith("MODEL no ") or
                 line.startswith("MODEL walk=off") or
                 line.startswith("MODEL c_persist")]
        # Only the oracle's verdict counts as a catch; a store that would
        # not start or a pass that never ended is reported apart.
        failed_seeds = sorted(int(m.group(1)) for line in fails
                              if line.startswith("MODEL FAIL")
                              for m in [re.search(r"seed=(\d+)", line)] if m)
        other = [(i, rc, first) for i, (rc, _, first, _) in enumerate(res)
                 if rc != 0 and not fails]
        totals = [line for _, model, _, _ in res for line in model
                  if line.startswith("MODEL total")]
        for line in [l for _, model, _, _ in res for l in model]:
            print("%s %s %s" % (b, tag, line))
        verdict = ("CAUGHT at seed %d" % failed_seeds[0]) if failed_seeds \
            else ("FAILED: %s" % fails[0] if fails else
                  ("VTC FAILED: %s" % other[0][2] if other else "passed"))
        if verdict == "passed":
            verdict = unexercised(totals, trim)
        line = "%s\t%s\tseeds run %d of %d\t%s\t%.0fs" % (
            b, tag, len(done), len(seeds), verdict, time.time() - t0)
        summary.append(line)
        print("=== " + line, flush=True)
        for t in totals:
            print("    " + t, flush=True)
        if verdict != "passed":
            status = 1
    with open(os.path.join(results, "summary-%s.tsv" % tag), "a") as f:
        f.write("\n".join(summary) + "\n")
    shutil.rmtree(tdir, ignore_errors=True)
    sys.exit(status)


if __name__ == "__main__":
    main()
