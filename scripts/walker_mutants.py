#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Walker retirement mutants, run inside the build container.

Called by scripts/docker-test-walker-mutants.sh, which sets PATH, ROCKSDB
and HOGAN_ROCKSDB_LIB. Each mutant is a list of replacements of exact text
in a copy of the source. Every replacement must match exactly once; a
replacement that matches nowhere or more than once is an error of this
script, not a result.

For each mutant the named tests run against a build of the mutated copy.
A named test that fails rejects the mutant, one that passes lets it
survive, and a build that fails is an error of the mutant's text. With
HOGAN_MUTANT_BODY=1 each named test also runs as a copy in which every
counter assertion, except the few that prove the test's setup, has become
a wait that goes on whatever the counter says. Those copies stop only on a
body, a status, or a step they cannot take, and so answer whether the
mutant makes the cache serve a purged body. With HOGAN_MUTANT_REPEAT=n
every run is made n times against the one build, and a named test rejects
its mutant only if it fails all n times.
"""

import concurrent.futures
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

HOGAN = "/hogan"
WORK = HOGAN + "/.work"
ROOT = WORK + "/walker-gate"
# A separate HOGAN_MUTANT_BUILD lets a mutant run rebuild while model runs
# load the builds in the default place.
BUILD = os.path.join(HOGAN, os.environ.get("HOGAN_MUTANT_BUILD",
                                          ".work/walker-gate/build"))
VTC_TIMEOUT = "300"

WALK = "src/hogan_walk.inc"
STORAGE = "src/hogan_storage.c"
STALE = "src/hogan_stale.inc"
GEN = "src/hogan_generations.c"
PURGE = "src/hogan_purge.inc"

# name: (kind, rule, [(file, old, new), ...], [tests])
# kind "gate": must be rejected. kind "equivalent": a line read to be
# unreachable while a walker runs, or not needed for retirement to be
# safe; run on request to show it survives.
MUTANTS = {
    "walk_cut": ("gate", "R1: generation below the cut",
        [(WALK, "\tif (generation >= w->cut)\n",
          "\tif (generation >= w->cut && 0)\n")],
        ["hogan_walk_repurge.vtc"]),
    "walk_notcleared": ("gate", "R2: tags found still carried keep their entry",
        [(WALK, "\tif (w->clears_nothing || hogan_walk_set_has(&w->set, d))\n",
          "\tif (w->clears_nothing || (hogan_walk_set_has(&w->set, d) && 0))\n")],
        ["hogan_walk_notcleared.vtc", "hogan_walk_reader_queued.vtc",
         "hogan_walk_held.vtc", "hogan_walk_304_after.vtc",
         "hogan_walk_304_move.vtc", "hogan_walk_reader.vtc",
         "hogan_walk_304_before.vtc"]),
    "walk_fence": ("gate", "R3: wait for the fence",
        [(WALK, "\t\tif (!hogan_walk_fenced(w, fence))\n",
          "\t\tif (!hogan_walk_fenced(w, fence * 0))\n")],
        ["hogan_walk_fence.vtc"]),
    "walk_sync": ("gate", "R3: the WAL sync must succeed",
        [(WALK, "\tif (sync_err != NULL) {\n",
          "\tif (sync_err != NULL && 0) {\n")],
        ["hogan_walk_sync_fail.vtc"]),
    "walk_fetch": ("gate", "R4: below the lowest running reservation",
        [(WALK, "\tif (generation >= lowest)\n",
          "\tif (generation >= lowest && 0)\n")],
        ["hogan_walk_slow_fetch.vtc", "hogan_walk_fetch_retry.vtc"]),
    "walk_newest": ("gate", "R5: never the newest entry",
        [(WALK, "\tif (generation == high)\n",
          "\tif (generation == high && 0)\n")],
        ["hogan_walk_newest.vtc"]),
    "walk_free_order": ("gate", "R6: objfree queues the delete before dropping the set",
        [(STORAGE, "\thogan_free_delete(sc, ho, saved);\n",
          "\t{ if (hogan_flags(ho) & HO_F_TAGGED) { (void)hogan_tag_pending_drop(sc, ho->id); } hogan_test_gate(sc->test_free_gate); hogan_free_delete(sc, ho, saved); }\n")],
        ["hogan_walk_free_order.vtc"]),
    "walk_start_atomic": ("gate", "R7: snapshot and queued sets in one hold",
        [(WALK, "\tsnap = hogan_walk_snapshot(sc);\n",
          "\tPTOK(pthread_mutex_unlock(&sc->tag_order_mtx)); snap = hogan_walk_snapshot(sc); PTOK(pthread_mutex_lock(&sc->tag_order_mtx));\n")],
        ["hogan_walk_start_atomic.vtc"]),
    "walk_recheck": ("gate", "R8: stop conditions checked again in each retirement hold",
        [(WALK, "\tif ((why = hogan_walk_blocked(sc, 1, &error)) != NULL) {\n",
          "\tif ((why = hogan_walk_blocked(sc, 1, &error)) != NULL && 0) {\n")],
        ["hogan_walk_retry_uncertain.vtc"]),
    "walk_retry_live": ("gate", "the retry reads the live generation",
        [(WALK, "\t\tif (!hg_map_get(w->sc->tag_gen, &e->d, &generation))\n",
          "\t\tif (!hg_map_get(w->sc->tag_gen, &e->d, &generation) || (generation = e->generation, 0))\n")],
        ["hogan_walk_retry_repurge.vtc"]),
    "walk_queued": ("gate", "the start looks at the queued tag sets",
        [(WALK, "\tfor (b = 0; b < HOGAN_PENDING_BUCKETS; b++) {\n",
          "\tfor (b = 0; b < HOGAN_PENDING_BUCKETS && 0; b++) {\n")],
        ["hogan_walk_queued.vtc", "hogan_walk_copying.vtc",
         "hogan_walk_unsaved_disk.vtc", "hogan_walk_save_cancelled.vtc"]),
    "walk_scan_error": ("gate", "a record that cannot be decoded clears nothing",
        [(WALK, "\t\thogan_walk_spoil(w, \"a record could not be decoded\", 1);\n",
          "\t\t(void)0;\n")],
        ["hogan_walk_record_corrupt.vtc"]),
    "walk_iter_error": ("gate", "an iterator error clears nothing",
        [(WALK, "\t\tif (iter_err != NULL) {\n",
          "\t\tif (iter_err != NULL && 0) {\n")],
        ["hogan_walk_iter_error.vtc"]),
    "walk_set_overflow": ("gate", "a full set of tags not cleared clears nothing",
        [(WALK, "\t\thogan_walk_spoil(w, \"more tags still carried than a pass tracks\", 1);\n",
          "\t\t(void)0;\n")],
        ["hogan_walk_set_overflow.vtc"]),

    # Beyond the stage 3 table.
    "walk_spoiled": ("gate", "R2: a pass that clears nothing retires nothing",
        [(WALK, "\tif (w->clears_nothing || hogan_walk_set_has(&w->set, d))\n",
          "\tif (hogan_walk_set_has(&w->set, d))\n")],
        ["hogan_walk_record_corrupt.vtc", "hogan_walk_set_overflow.vtc"]),
    "walk_scan_none": ("gate", "the scan looks at every saved record",
        [(WALK, "\tif (kl != 8)\n\t\treturn;\n",
          "\tif (kl != 8 || 1)\n\t\treturn;\n")],
        ["hogan_walk_notcleared.vtc"]),
    "walk_queued_mark": ("gate", "every queued set is looked at, also past the kill list's bound",
        [(WALK, "\t\tfor (p = sc->tag_pending[b]; p != NULL; p = p->next) {\n",
          "\t\tfor (p = sc->tag_pending[b]; p != NULL && w->nqid < w->qid_max; p = p->next) {\n")],
        ["hogan_walk_queued_bound.vtc", "hogan_walk_queued_bound_on.vtc"]),
    "walk_no_delete": ("gate", "objfree queues a delete for a saved object",
        [(STORAGE, "\thogan_free_delete(sc, ho, saved);\n",
          "\thogan_free_delete(sc, ho, saved * 0);\n")],
        ["hogan_walk_flow.vtc"]),
    "walk_fence_early": ("gate", "R3: the fence is queued after the start of the pass",
        [(WALK, "\tsnap = hogan_walk_start(w);\n\tHOGAN_WALK_GATE(sc, \"started\");\n\tfence = hogan_walk_fence(w);\n",
          "\tfence = hogan_walk_fence(w);\n\tHOGAN_WALK_GATE(sc, \"started\");\n\tsnap = hogan_walk_start(w);\n")],
        ["hogan_walk_fence.vtc", "hogan_walk_free_order.vtc",
         "hogan_walk_fence_order.vtc"]),
    "walk_fence_number": ("gate", "R3: the pass waits for its own fence",
        [(WALK, "\t\tdone = sc->walk_fenced >= fence;\n",
          "\t\tdone = sc->walk_fenced + 1 >= fence;\n")],
        ["hogan_walk_fence.vtc"]),
    "walk_cut_edge": ("gate", "R1: the cut is the next ID, not one more",
        [(WALK, "\tw->cut = sc->next_id;\n",
          "\tw->cut = sc->next_id + 1;\n")],
        ["hogan_walk_repurge.vtc", "hogan_walk_repurge_scanned.vtc"]),
    "walk_lowest": ("gate", "R4: the lowest reservation, not the newest",
        [(WALK, "\tfs = VTAILQ_FIRST(&sc->tag_fetches);\n",
          "\tVTAILQ_FOREACH(fs, &sc->tag_fetches, list) if (VTAILQ_NEXT(fs, list) == NULL) break;\n")],
        ["hogan_walk_slow_fetch.vtc", "hogan_walk_slow_fetch_two.vtc",
         "hogan_walk_fetch_retry.vtc"]),
    "walk_written_unlocked": ("gate", "tag_order_mtx held from the decision to the removal in RAM",
        [(WALK, "\tHOGAN_WALK_GATE(sc, \"written\");\n",
          "\tPTOK(pthread_mutex_unlock(&sc->tag_order_mtx)); hogan_change_unlock(sc); HOGAN_WALK_GATE(sc, \"written\"); hogan_change_lock(sc); PTOK(pthread_mutex_lock(&sc->tag_order_mtx));\n")],
        ["hogan_walk_kill9_written.vtc", "hogan_walk_written_repurge.vtc"]),
    "walk_registry_early": ("gate", "objects enter the registry only at OEV_INSERT",
        [(STORAGE, "\tho = hogan_ho(oc);\n\t/* Pending insertion rechecks both the replacement reservation and any\n",
          "\tho = hogan_ho(oc);\n\t(void)hogan_reg_insert(sc, oc, ho);\n\t/* Pending insertion rechecks both the replacement reservation and any\n")],
        ["hogan_walk_registry.vtc"]),
    "walk_r8_uncertain": ("gate", "R8: an uncertain history, checked at retirement only",
        [(WALK, "\tif (sc->tag_uncertain)\n",
          "\tif (sc->tag_uncertain && !order)\n")],
        ["hogan_walk_retry_uncertain.vtc"]),

    # The history table's rebuilds. A rebuild that loses an entry forgets
    # a purge.
    "map_rebuild_drop": ("gate", "a rebuild copies every entry",
        # next_capacity is 0 until the copy is done, so it marks the
        # first entry met, which is left out.
        [(GEN, "\t\tif (m->slots[i].generation != 0)\n\t\t\tnext[hg_probe(",
          "\t\tif (m->slots[i].generation != 0 && (m->next_capacity != 0 || (m->next_capacity = 1) == 0))\n\t\t\tnext[hg_probe(")],
        ["hogan_walk_map_small.vtc"]),
    "map_look_restart": ("gate", "the look begins again after a rebuild",
        [(WALK, "\tif (rebuilds == w->rebuilds)\n\t\treturn;\n",
          "\tif (rebuilds == w->rebuilds || 1)\n\t\treturn;\n")],
        ["hogan_walk_map.vtc"]),
    "map_grow_first": ("gate", "room is made before the purge's write",
        [(PURGE, "\tif (slots != 0 && hogan_tag_gen_rebuild(sc, slots) != 0) {\n",
          "\tif (slots != 0 && 0 && hogan_tag_gen_rebuild(sc, slots) != 0) {\n")],
        ["hogan_walk_map_small.vtc"]),
    "map_fit_stopped": ("gate", "no shrink after a look that stopped",
        [(WALK, "\tif (!w->stopped)\n\t\thogan_walk_fit(w);\n",
          "\tif (1)\n\t\thogan_walk_fit(w);\n")],
        ["hogan_walk_map_stop.vtc"]),
    "map_fit_midlook": ("gate", "no shrink before the look has ended",
        [(WALK, "\twhile (hogan_walk_run(w, &pos, 0) && !hogan_walk_give_way(w))\n\t\tcontinue;\n",
          "\twhile (hogan_walk_run(w, &pos, 0) && !hogan_walk_give_way(w))\n\t\thogan_walk_fit(w);\n")],
        ["hogan_walk_map_stop.vtc"]),

    # A purge's trim. Dropping an entry without the floor over it forgets
    # a purge.
    "trim_floor": ("gate", "a trim raises the floor over what it drops",
        [(PURGE, "\t\tif (trim[ndrop - 1].generation > floor)\n\t\t\tfloor = trim[ndrop - 1].generation;\n",
          "")],
        ["hogan_tags_trim_chunk.vtc"]),
    "trim_boundary": ("gate", "the floor is the newest entry dropped, not the one before",
        [(PURGE, "\t\tif (trim[ndrop - 1].generation > floor)\n\t\t\tfloor = trim[ndrop - 1].generation;\n",
          "\t\tif (trim[ndrop > 1 ? ndrop - 2 : 0].generation > floor)\n\t\t\tfloor = trim[ndrop > 1 ? ndrop - 2 : 0].generation;\n")],
        ["hogan_tags_trim_chunk.vtc"]),
    "trim_newest": ("gate", "a trim drops the oldest entries",
        [(GEN, "\treturn (a < b);\n", "\treturn (a > b);\n")],
        ["hogan_tags_trim_chunk.vtc"]),
    "trim_repurged": ("gate", "an entry the batch purges again is not among those dropped",
        [(PURGE, "found = hg_map_oldest(sc->tag_gen, nold, skip, nskip, old);",
          "found = hg_map_oldest(sc->tag_gen, nold, skip, 0, old);")],
        ["hogan_tags_trim_chunk.vtc"]),
    "floor_ignore": ("gate", "objects below the trim floor are stale",
        [(STALE, "\tif (id < floor || id == 0) {\n",
          "\tif (id == 0) {\n")],
        ["hogan_tags_floor.vtc"]),
    "walk_trim_unlocked": ("gate", "retirement cannot change history while a purge selects a trim",
        [(WALK, "\tint error, more = 0, retired = 0;\n\n\thogan_change_lock(sc);\n",
          "\tint error, more = 0, retired = 0;\n"),
         (WALK, "\tPTOK(pthread_mutex_unlock(&sc->tag_order_mtx));\n\thogan_change_unlock(sc);\n\tif (!late) {\n",
          "\tPTOK(pthread_mutex_unlock(&sc->tag_order_mtx));\n\tif (!late) {\n"),
         (STORAGE, "#define HOGAN_CHANGE_HELD(sc)\tassert(hogan_change_holder == (sc))\n",
          "#define HOGAN_CHANGE_HELD(sc)\t((void)0)\n")],
        ["hogan_walk_trim_lock.vtc"]),

    # The short gap while the history is more than half full. Timing only:
    # no purge can be forgotten, so the body runs cannot fail.
    "walk_full_wait": ("gate", "the short gap only with walk=on and while passes retire",
        [(WALK, "\tif (sc->walk == HOGAN_WALK_ON && count > limit / 2 &&\n\t    (!w->last_full || w->retired > 0) && wait > HOGAN_WALK_FULL_WAIT)\n",
          "\tif (count > limit / 2 && wait > HOGAN_WALK_FULL_WAIT)\n")],
        ["hogan_walk_gap_full_kill.vtc", "hogan_walk_gap_full_on.vtc"]),
    "walk_full_kill": ("gate", "walk=kill never shortens the gap",
        [(WALK, "\tif (sc->walk == HOGAN_WALK_ON && count > limit / 2 &&\n",
          "\tif (sc->walk >= HOGAN_WALK_KILL && count > limit / 2 &&\n")],
        ["hogan_walk_gap_full_kill.vtc"]),
    "walk_full_retired": ("gate", "the short gap goes on while passes retire",
        [(WALK, "\t    (!w->last_full || w->retired > 0) && wait > HOGAN_WALK_FULL_WAIT)\n",
          "\t    (!w->last_full || 0) && wait > HOGAN_WALK_FULL_WAIT)\n")],
        ["hogan_walk_gap_full_on.vtc"]),

    # An entry the look skipped stays until the next purge; nothing is
    # forgotten, and the body run fails only on its wait for the pass.
    "walk_confirm_retired": ("gate", "no pass follows one that retired",
        [(WALK, "\tw->confirm = w->set.count > 0 || w->clears_nothing || w->killed > 0 ||\n\t    w->retired > 0 || w->unresolved > 0 || w->queued_left > 0 ||\n\t    w->held_left > 0;\n",
          "\tw->confirm = w->set.count > 0 || w->clears_nothing || w->killed > 0 ||\n\t    w->unresolved > 0 || w->queued_left > 0 || w->held_left > 0;\n")],
        ["hogan_walk_confirm_retired.vtc"]),
    "walk_unresolved_no_retry": ("gate", "a registry miss receives another pass",
        [(WALK, "\tw->confirm = w->set.count > 0 || w->clears_nothing || w->killed > 0 ||\n\t    w->retired > 0 || w->unresolved > 0 || w->queued_left > 0 ||\n\t    w->held_left > 0;\n",
          "\tw->confirm = w->set.count > 0 || w->clears_nothing || w->killed > 0 ||\n\t    w->retired > 0 || w->queued_left > 0 || w->held_left > 0;\n")],
        ["hogan_walk_floor_unresolved.vtc"]),
    "walk_retry_failure_no_confirm": ("gate", "a failed delayed retry schedules a new pass",
        [(WALK, "\tif (w->clears_nothing || w->retired != retired)\n",
          "\tif (w->retired != retired)\n")],
        ["hogan_walk_retry_failure.vtc"]),

    # Cost only: a walk=kill pass that looks at the history forgets
    # nothing, so the body runs cannot fail.
    "walk_kill_look": ("gate", "walk=kill does not look at the history",
        [(WALK, "\tif (!w->stopped && sc->walk != HOGAN_WALK_KILL)\n",
          "\tif (!w->stopped)\n")],
        ["hogan_walk_stub.vtc"]),

    "walk_r8_unready": ("equivalent", "R8: startup not ready, checked at retirement only",
        [(WALK, "\telse if (sc->tag_startup_unready)\n",
          "\telse if (sc->tag_startup_unready && !order)\n")],
        ["hogan_walk_retry_uncertain.vtc"]),
    "walk_r8_lost": ("equivalent", "R8: writer lost or stopped, checked at retirement only",
        [(WALK, "\tif (sc->q_lost || !sc->q_running)\n",
          "\tif ((sc->q_lost || !sc->q_running) && !order)\n")],
        ["hogan_walk_stop_fence.vtc"]),
    "walk_r8_failing": ("equivalent", "R8: writer failing, checked at retirement only",
        [(WALK, "\telse if (sc->q_failing) {\n",
          "\telse if (sc->q_failing && !order) {\n")],
        ["hogan_walk_unsaved_outage.vtc"]),
    "walk_r8_closing": ("equivalent", "R8: store closing, checked at retirement only",
        [(WALK, "\tif (hogan_closing(sc))\n\t\treturn (\"the store is closing\");\n",
          "\tif (hogan_closing(sc) && !order)\n\t\treturn (\"the store is closing\");\n")],
        ["hogan_walk_stop_fence.vtc"]),
    "walk_fence_failed": ("equivalent", "the writer publishes a fence only after a good write",
        [(STORAGE, "\t\tif (err == NULL && !sc->q_lost && fence > sc->walk_fenced)\n",
          "\t\tif (fence > sc->walk_fenced)\n")],
        ["hogan_walk_fence.vtc", "hogan_walk_stop_fence.vtc"]),
    "walk_retry_reset": ("equivalent", "no retry after a pass that stopped or cleared nothing",
        [(WALK, "\tif (w->stopped || w->clears_nothing)\n\t\tw->nheld = 0;\n",
          "\tif (0)\n\t\tw->nheld = 0;\n")],
        ["hogan_walk_retry_uncertain.vtc", "hogan_walk_retire_fail.vtc"]),
}

# Counters that prove a test's setup: the writer has saved, written or
# deleted what the test needs. They stay hard in the body copies.
HARD = {"c_persist", "g_queue_items", "c_delete", "g_loaded", "c_batch",
        "c_test_tag_pending_drop_hit",
        # Waits that must not fork: a soft expect is a shell.
        "c_tag_stale"}
# Where one of those is the effect a mutant changes, not setup.
SOFT_IN = {"hogan_walk_free_order.vtc": {"c_delete"},
           "hogan_walk_flow.vtc": {"c_delete"}}
EXPECT = re.compile(r"^(\s*)vinyl (v\d+) -expect (\S+) (==|!=|<=|>=|<|>) (\S+)\s*$")
LOGEXPECT_START = re.compile(r"^logexpect l\d+ .*\{\s*$")
LOGEXPECT_WAIT = re.compile(r"^logexpect l\d+ -wait\s*$")

SOFT_EXPECT = """#!/bin/sh
# hogan_soft_expect.sh INSTANCE COUNTER OP VALUE: waits up to 1.5 s for
# COUNTER OP VALUE, and then goes on either way. Not the 5 s of
# vinyl -expect: a few misses in a row would outlast shortlived, and an
# object not saved would expire before the body check.
got=
for i in $(seq 15); do
	got=$(vinylstat -n "$1" -1 -f "$2" 2>/dev/null | awk 'NR == 1 {print $2}')
	if [ -n "$got" ]; then
		case "$3" in
		==) [ "$got" -eq "$4" ] && exit 0 ;;
		!=) [ "$got" -ne "$4" ] && exit 0 ;;
		\\<) [ "$got" -lt "$4" ] && exit 0 ;;
		\\>) [ "$got" -gt "$4" ] && exit 0 ;;
		\\<=) [ "$got" -le "$4" ] && exit 0 ;;
		\\>=) [ "$got" -ge "$4" ] && exit 0 ;;
		esac
	fi
	sleep 0.1
done
echo "soft expect missed: $2 is $got, not $3 $4"
exit 0
"""


def log(msg):
    print(msg, flush=True)


def selected():
    want = os.environ.get("HOGAN_MUTANTS", "gate").split()
    names = []
    for w in want:
        if w in ("gate", "equivalent", "all"):
            names += [n for n, m in MUTANTS.items()
                      if w == "all" or m[0] == w]
        elif w in MUTANTS:
            names.append(w)
        else:
            sys.exit("unknown mutant: %s" % w)
    return list(dict.fromkeys(names))


def source_digest():
    digest = hashlib.sha256()
    for f in sorted(os.listdir(HOGAN + "/src")):
        with open(os.path.join(HOGAN, "src", f), "rb") as fh:
            digest.update(f.encode() + b"\0" + fh.read())
    return digest.hexdigest()


def stamp_of(name):
    """What a build of name is made from: the source and the mutant."""
    edits = MUTANTS[name][2] if name != "baseline" else []
    return hashlib.sha256((source_digest() + repr(edits)).encode()).hexdigest()


def write_stamp(name):
    with open(os.path.join(BUILD, name, "stamp"), "w") as f:
        f.write(stamp_of(name) + "\n")


def stamp_ok(name):
    try:
        with open(os.path.join(BUILD, name, "stamp")) as f:
            return f.read().strip() == stamp_of(name)
    except OSError:
        return False


def copy_source(name):
    d = os.path.join(BUILD, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d + "/scripts")
    for f in ("Makefile", "rocksdb.pin"):
        shutil.copy2(os.path.join(HOGAN, f), d)
    shutil.copytree(HOGAN + "/src", d + "/src")
    shutil.copy2(HOGAN + "/scripts/check-build.sh", d + "/scripts")
    return d


def mutate(name, d):
    for path, old, new in MUTANTS[name][2]:
        p = os.path.join(d, path)
        with open(p) as f:
            text = f.read()
        n = text.count(old)
        if n != 1:
            return "anchor matches %d times in %s: %r" % (n, path, old)
        with open(p, "w") as f:
            f.write(text.replace(old, new, 1))
    return None


def build(d, out):
    log_path = os.path.join(out, "build.log")
    with open(log_path, "w") as f:
        r = subprocess.run(
            ["make", "-B", "-j4", "-C", d,
             "VINYLSRC=%s/vinyl-src" % WORK,
             "VINYLBUILD=%s/vinyl-build" % WORK,
             "ROCKSDB=" + os.environ["ROCKSDB"], "O=%s/out" % d,
             "HOGAN_DEBUG=1"],
            stdout=f, stderr=subprocess.STDOUT)
    return r.returncode == 0


def first_failure(text):
    for line in text.splitlines():
        if line.startswith("---- "):
            return re.sub(r"\s+", " ", line[5:]).strip()
    return ""


def run_vtc(libdir, testdir, test, log_path):
    t0 = time.time()
    with open(log_path, "w") as f:
        r = subprocess.run(
            ["vinyltest", "-k", "-l", "-v", "-b", "128M", "-j1",
             "-t", VTC_TIMEOUT,
             "-Dlibhogan=%s/libhogan.so" % libdir,
             "-Dvmodhogan=%s/libvmod_hogan.so" % libdir,
             "-Drocksdb=" + os.environ["ROCKSDB"], test],
            cwd=testdir, stdout=f, stderr=subprocess.STDOUT)
    with open(log_path, errors="replace") as f:
        text = f.read()
    return r.returncode, first_failure(text), time.time() - t0, text


def inconclusive(line):
    low = line.lower()
    if "timed out" in low or "timeout" in low:
        return "timeout"
    if "vcl does not compile" in low or "cannot stat" in low:
        return "setup"
    if "panic" in low or "bad exit" in low:
        return "panic"
    return None


def body_assertion_line(line):
    # http_rxchar asserts when a client is sent more than vtest can hold:
    # hogan_walk_held.vtc's old /big is 32 MiB, its new body 3 bytes.
    # A generic shell expectation can be a progress wait. Calling that a
    # served body made the report claim evidence it did not have.
    return ("resp.body" in line or "resp.bodylen" in line or
            "http_rxchar" in line)


def classifier_selftest():
    cases = {
        "expect resp.body == \"old\"": True,
        "expect resp.bodylen == 3": True,
        "http_rxchar failed": True,
        "shell_expect pass did not arrive": False,
        "shell expect timed out waiting for a pass": False,
        "client c1 -wait failed": False,
    }
    for line, expected in cases.items():
        if body_assertion_line(line) != expected:
            raise AssertionError("body classifier misread: %s" % line)


def make_body_tests(dest, tests):
    shutil.rmtree(dest, ignore_errors=True)
    shutil.copytree(HOGAN + "/tests", dest)
    with open(os.path.join(dest, "hogan_soft_expect.sh"), "w") as f:
        f.write(SOFT_EXPECT)
    report = []
    for t in tests:
        src = os.path.join(HOGAN, "tests", t)
        out, softened = [], 0
        in_logexpect = False
        with open(src) as f:
            for line in f:
                # A log line is a counter by another name: a missing one
                # would hold the test at "logexpect -wait" short of the
                # body check, so the body copy drops logexpect altogether.
                if LOGEXPECT_START.match(line):
                    in_logexpect = True
                    softened += 1
                    continue
                if in_logexpect:
                    if line.startswith("} -start"):
                        in_logexpect = False
                    continue
                if LOGEXPECT_WAIT.match(line):
                    continue
                m = EXPECT.match(line)
                if m and (m.group(3).split(".")[-1] not in HARD or
                          m.group(3).split(".")[-1] in SOFT_IN.get(t, ())):
                    ind, inst, ctr, op, val = m.groups()
                    out.append('%sshell {sh ${testdir}/hogan_soft_expect.sh '
                               '${%s_name} %s "%s" %s}\n' %
                               (ind, inst, ctr, op, val))
                    softened += 1
                else:
                    out.append(line)
        with open(os.path.join(dest, t), "w") as f:
            f.writelines(out)
        report.append("%s: %d counter assertions made soft" % (t, softened))
    return report


def main():
    if os.environ.get("HOGAN_MUTANT_SELFTEST") == "1":
        classifier_selftest()
        print("walker mutant classifier self-test passed")
        return
    names = selected()
    body = os.environ.get("HOGAN_MUTANT_BODY", "1") == "1"
    jobs = int(os.environ.get("HOGAN_MUTANT_JOBS", "3"))
    repeat = int(os.environ.get("HOGAN_MUTANT_REPEAT", "1"))
    results = os.path.join(HOGAN, os.environ.get(
        "HOGAN_MUTANT_OUT", ".work/walker-gate/mutants"))
    shutil.rmtree(results, ignore_errors=True)
    os.makedirs(results)
    os.makedirs(BUILD, exist_ok=True)

    log("=== source sha256 %s" % source_digest())

    tests = sorted({t for n in names for t in MUTANTS[n][3]})
    missing = {t for t in tests if not os.path.exists(HOGAN + "/tests/" + t)}
    for t in sorted(missing):
        log("=== missing VTC %s" % t)
    tests = [t for t in tests if t not in missing]

    body_dir = os.path.join(ROOT, "tests-body")
    if body:
        for line in make_body_tests(body_dir, tests):
            log("=== " + line)

    built = {}
    for name in ["baseline"] + names:
        d = copy_source(name)
        os.makedirs(os.path.join(results, name), exist_ok=True)
        err = mutate(name, d) if name != "baseline" else None
        if err:
            built[name] = ("anchor", err)
            log("=== %s: SCRIPT ERROR, %s" % (name, err))
            continue
        if name != "baseline":
            subprocess.run("diff -u %s/src %s/src > %s/%s/mutant.diff" %
                           (HOGAN, d, results, name), shell=True)
        ok = build(d, os.path.join(results, name))
        if ok:
            write_stamp(name)
        built[name] = ("ok", d + "/out") if ok else ("build", "build failed")
        log("=== %s: build %s" % (name, "ok" if ok else "FAILED"))
    if built["baseline"][0] != "ok":
        sys.exit("baseline build failed")

    modes = ("named", "body") if body else ("named",)
    jobs_list = []
    for r in range(repeat):
        for t in tests:
            for mode in modes:
                jobs_list.append(("baseline", t, mode, r))
        for n in names:
            if built[n][0] != "ok":
                continue
            for t in MUTANTS[n][3]:
                if t in missing:
                    continue
                for mode in modes:
                    jobs_list.append((n, t, mode, r))

    def one(job):
        n, t, mode, r = job
        lib = built[n][1]
        tdir = body_dir if mode == "body" else HOGAN + "/tests"
        lp = os.path.join(results, n, "%s.%s.log" % (t, mode) if repeat == 1
                          else "%s.%s.%d.log" % (t, mode, r + 1))
        rc, line, secs, text = run_vtc(lib, tdir, t, lp)
        if rc == 0:
            soft = text.count("soft expect missed")
            return job, rc, line, secs, "passed", soft
        soft = text.count("soft expect missed")
        # The store would not open again after a restart: no old body, but
        # no cache either, and with auto_restart a crash loop.
        if mode == "body" and "start command failed" in line:
            return job, rc, line, secs, "failed:reopen", soft
        why = inconclusive(line)
        if why:
            return job, rc, line, secs, "inconclusive:" + why, soft
        if mode == "body":
            kind = "body-assertion" if body_assertion_line(line) else "other"
            return job, rc, line, secs, "failed:" + kind, soft
        return job, rc, line, secs, "failed", soft

    out = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for job, rc, line, secs, outcome, soft in ex.map(one, jobs_list):
            out[job] = (rc, line, secs, outcome, soft)
            log("--- %-22s %-38s %-5s %-24s %5.1fs soft=%d %s" %
                (job[0], job[1], job[2] if repeat == 1 else
                 "%s.%d" % (job[2], job[3] + 1), outcome, secs, soft, line))

    def tally(words):
        """One outcome as is; several as counts, so a test that rejects
        a mutant only some of the time shows as such."""
        if repeat == 1:
            return words[0]
        counts = {}
        for w in words:
            counts[w] = counts.get(w, 0) + 1
        return ", ".join("%s %d/%d" % (w, c, repeat)
                         for w, c in sorted(counts.items()))

    rows = []
    status = 0
    for t in tests:
        for mode in modes:
            for r in range(repeat):
                o = out[("baseline", t, mode, r)]
                if o[3] != "passed":
                    status = 1
                    rows.append("baseline\t-\t%s\t%s\tBASELINE FAILED\t%s" %
                                (t, mode if repeat == 1 else
                                 "%s.%d" % (mode, r + 1), o[1]))
    for n in names:
        kind, rule = MUTANTS[n][0], MUTANTS[n][1]
        if built[n][0] != "ok":
            rows.append("%s\t%s\t-\t-\tSCRIPT ERROR (%s)\t%s" %
                        (n, kind, built[n][0], built[n][1]))
            status = 1
            continue
        rejected = False
        for t in MUTANTS[n][3]:
            if t in missing:
                rows.append("%s\t%s\t%s\tMISSING VTC" % (n, kind, t))
                continue
            named_runs = [out[(n, t, "named", r)] for r in range(repeat)]
            # With repeats, a test rejects only if it does so every time.
            if all(o[3] == "failed" for o in named_runs):
                rejected = True
            named = tally([{"failed": "rejected", "passed": "survived"}.get(
                o[3], o[3]) for o in named_runs])
            body_runs = [out[(n, t, "body", r)] for r in range(repeat)
                         if (n, t, "body", r) in out]
            bodytxt = "-" if not body_runs else tally([{
                "passed": "no purged body",
                "failed:body-assertion": "PURGED BODY ASSERTION FAILED",
                "failed:reopen": "store will not reopen",
            }.get(b[3], b[3]) for b in body_runs])
            rows.append("%s\t%s\t%s\tnamed: %s\tbody: %s\tnamed: %s | body: %s" %
                        (n, kind, t, named, bodytxt, named_runs[0][1],
                         "" if not body_runs else body_runs[0][1]))
        if kind == "gate" and not rejected:
            status = 1
        rows.append("%s\t%s\tRESULT\t%s\t%s\t%s" %
                    (n, kind, "rejected" if rejected else "SURVIVED",
                     rule, ""))
    with open(os.path.join(results, "table.tsv"), "w") as f:
        f.write("\n".join(rows) + "\n")
    log("\n=== table")
    for r in rows:
        log(r)
    sys.exit(status)


if __name__ == "__main__":
    main()
