#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Record expected IDs, versions and tags from HTTP, before opening the store."""
import hashlib
import http.client
import importlib.util
import json
from pathlib import Path
import sys


def request(host, port, method, path, expected=None):
    connection = http.client.HTTPConnection(host, port, timeout=10)
    try:
        connection.request(method, path)
        response = connection.getresponse()
        body = response.read()
        if response.status != 200:
            raise RuntimeError(f'{method} {path}: HTTP {response.status}')
        if expected is None:
            return None
        version, tags = expected
        if body != version.encode():
            raise RuntimeError(f'{path}: wrong origin version {body!r}')
        oid = int(response.getheader('X-Hogan-ID', '0'))
        if oid <= 0:
            raise RuntimeError('missing object ID reservation witness')
        return {'id': oid, 'state': 'retained', 'version': version,
                'body_sha256': hashlib.sha256(body).hexdigest(), 'tags': tags}
    finally:
        connection.close()


def main():
    if sys.argv[1] in ('fill', 'replace', 'purge'):
        host, port, output = sys.argv[2], int(sys.argv[3]), Path(sys.argv[4])
        if sys.argv[1] == 'fill':
            old = request(host, port, 'GET', '/a', ('a-v0', ['shared', 'a', 'third']))
            keep = request(host, port, 'GET', '/b', ('b-v0', ['shared', 'b', 'third', 'fourth']))
            evidence = {'objects': [old, keep]}
        else:
            evidence = json.loads(output.read_text())
            if sys.argv[1] == 'replace':
                request(host, port, 'PURGE', '/a')
                evidence['objects'][0]['state'] = 'deleted'
                evidence['objects'].append(request(host, port, 'GET', '/a', ('a-v1', ['shared', 'a', 'third', 'fourth'])))
                if len({row['id'] for row in evidence['objects']}) != 3:
                    raise RuntimeError('replacement reused an object ID')
            else:
                # VTC waits for every save before admitting this sole purge.
                # No other reservation can cross this deterministic cut.
                evidence['generation'] = max(row['id'] for row in evidence['objects']) + 1
                request(host, port, 'TAGPURGE', '/shared')
        output.write_text(json.dumps(evidence) + '\n')
    else:
        database, witness, ledger = Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4])
        walk = sys.argv[5] if len(sys.argv) > 5 else 'off'
        evidence = json.loads(witness.read_text())
        spec = importlib.util.spec_from_file_location('audit', Path(__file__).resolve().parents[1] / 'tools/hogan_cleanup_verify.py')
        verify = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(verify)
        store = verify.Store(database)
        try:
            identity = store.identity()
        finally:
            store.close_all()
        header = {'type': 'checkpoint', 'store': 'vtc-exact-audit', **identity,
                  'floor': 0, 'high': evidence['generation'],
                  'boundary': 'covered', 'witness': hashlib.sha256(witness.read_bytes()).hexdigest()}
        with ledger.open('w') as out:
            for row in [header, {'type': 'generation', 'tag': 'shared', 'generation': evidence['generation']}, *evidence['objects']]:
                out.write(json.dumps(row) + '\n')
        store = verify.Store(database)
        try:
            report = verify.audit(store, ledger, 'vtc-exact-audit', walk)
        finally:
            store.close_all()
        print(json.dumps(report, sort_keys=True))
        # Both objects left are purged: on disk and covered by the history,
        # or, only where the audit was told the walker ran, gone.
        if not report['ok'] or report['invalidated_primaries'] + report['purged_absent'] != 2:
            raise RuntimeError('actual Hogan store failed exact HTTP-witness audit')


if __name__ == '__main__':
    main()
