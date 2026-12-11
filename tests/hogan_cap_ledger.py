#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Expected victims and reservations come from HTTP assertions, not the DB."""
import hashlib
import importlib.util
import json
from pathlib import Path
import sys

spec = importlib.util.spec_from_file_location('verify', Path(__file__).resolve().parents[1] / 'tools/hogan_cleanup_verify.py')
verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(verify)
# usage: DB LEDGER [cap|disk [WALK]], WALK being the store's walk= setting
kind = sys.argv[3] if len(sys.argv) >= 4 else 'cap'
walk = sys.argv[4] if len(sys.argv) == 5 else 'off'
if kind == 'cap':
    generation, tag, live = 0, None, 2
    expected = [(1, 'a-1', 'replaced', 'deleted'), (2, 'b-1', 'other', 'deleted'),
                (3, 'c-1', 'survivor', 'retained'), (4, 'a-2', 'replaced', 'retained')]
elif kind == 'disk':
    generation, tag, live = 1048578, 'keep', 3
    expected = [(1, 'keep-1', 'keep', 'deleted'), (2, 'late-1', 'late', 'failed'),
                (4, 'late-2', 'late', 'failed'), (5, 'resume-1', 'resume', 'retained'),
                (1048577, 'late-3', 'late', 'retained'),
                (1048579, 'keep-2', 'keep', 'retained')]
else:
    raise SystemExit('unknown fixture')
store = verify.Store(sys.argv[1])
try:
    identity = store.identity()
finally:
    store.close_all()
header = {'type': 'checkpoint', 'store': kind + '-http-ledger', **identity,
          'floor': 0, 'high': generation, 'boundary': 'covered',
          'witness': kind + '-explicit-HTTP-IDs-and-mechanism-counters'}
rows = [header]
if kind == 'disk':
    rows.extend([{'type': 'generation', 'tag': 'late', 'generation': 3},
                 {'type': 'generation', 'tag': tag, 'generation': generation}])
for oid, value, tag, state in expected:
    rows.append({'id': oid, 'version': value, 'body_sha256': hashlib.sha256(value.encode()).hexdigest(),
                 'tags': [tag], 'state': state})
ledger = Path(sys.argv[2])
ledger.write_text(''.join(json.dumps(row) + '\n' for row in rows))
store = verify.Store(sys.argv[1])
try:
    report = verify.audit(store, ledger, kind + '-http-ledger', walk)
finally:
    store.close_all()
print(json.dumps(report, sort_keys=True))
if not report['ok'] or report['valid_primaries'] != live or report['invalidated_primaries'] != 0:
    raise SystemExit(1)
