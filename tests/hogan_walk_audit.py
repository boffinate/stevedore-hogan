#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Ledger and history fault for hogan_walk_audit.vtc, on a stopped store.

    hogan_walk_audit.py ledger DB LEDGER ID BODY TAG GENERATION SPARE
    hogan_walk_audit.py drop DB TAG

ledger writes the ledger of a store holding one object, ID with body BODY
and tag TAG, after a purge of TAG at GENERATION and one of the tag spare
at SPARE, the newest. drop deletes TAG's history entry, as a walker that
retired it too early would.
"""
import ctypes as C
import hashlib
import importlib.util
import json
from pathlib import Path
import sys

spec = importlib.util.spec_from_file_location('verify', Path(__file__).resolve().parents[1] / 'tools/hogan_cleanup_verify.py')
verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(verify)
STORE = 'walk-audit'


def ledger(database, path, oid, body, tag, generation, spare):
    store = verify.Store(database)
    try:
        identity = store.identity()
    finally:
        store.close_all()
    rows = [{'type': 'checkpoint', 'store': STORE, **identity, 'floor': 0, 'high': spare,
             'boundary': 'covered', 'witness': 'walk-audit-http-ids'},
            {'type': 'generation', 'tag': tag, 'generation': generation},
            {'type': 'generation', 'tag': 'spare', 'generation': spare},
            {'id': oid, 'state': 'retained', 'version': body,
             'body_sha256': hashlib.sha256(body.encode()).hexdigest(), 'tags': [tag]}]
    Path(path).write_text(''.join(json.dumps(row) + '\n' for row in rows))


def drop(database, tag):
    lib = verify.rocksdb_library()
    p = C.c_void_p
    for name, result, args in [
            ('options_create', p, []), ('options_destroy', None, [p]),
            ('open_column_families', p, [p, C.c_char_p, C.c_int, C.POINTER(C.c_char_p), C.POINTER(p),
                                         C.POINTER(p), C.POINTER(p)]),
            ('writeoptions_create', p, []), ('writeoptions_destroy', None, [p]),
            ('writeoptions_set_sync', None, [p, C.c_ubyte]),
            ('delete_cf', None, [p, p, p, C.c_char_p, C.c_size_t, C.POINTER(p)]),
            ('column_family_handle_destroy', None, [p]), ('close', None, [p])]:
        fun = getattr(lib, 'rocksdb_' + name)
        fun.restype, fun.argtypes = result, args
    count = len(verify.FAMILIES)
    opt = lib.rocksdb_options_create()
    names = (C.c_char_p * count)(*(n.encode() for n in verify.FAMILIES))
    handles = (p * count)()
    error = p()
    db = lib.rocksdb_open_column_families(opt, str(database).encode(), count, names,
                                          (p * count)(*([opt] * count)), handles, C.byref(error))
    if not db or error.value:
        raise SystemExit('open failed')
    wopt = lib.rocksdb_writeoptions_create()
    lib.rocksdb_writeoptions_set_sync(wopt, 1)
    key = verify.digest(tag)
    lib.rocksdb_delete_cf(db, wopt, handles[verify.FAMILIES.index('tag_gen')], key, len(key), C.byref(error))
    if error.value:
        raise SystemExit('delete failed')
    for handle in handles:
        lib.rocksdb_column_family_handle_destroy(handle)
    lib.rocksdb_close(db)
    lib.rocksdb_writeoptions_destroy(wopt)
    lib.rocksdb_options_destroy(opt)


if __name__ == '__main__':
    if sys.argv[1] == 'ledger':
        ledger(sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5], sys.argv[6], int(sys.argv[7]),
               int(sys.argv[8]))
    elif sys.argv[1] == 'drop':
        drop(sys.argv[2], sys.argv[3])
    else:
        raise SystemExit('usage: ledger DB LEDGER ID BODY TAG GENERATION SPARE | drop DB TAG')
