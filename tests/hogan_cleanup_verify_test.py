#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Independent RocksDB fixtures for exact store audit failure detection."""
import ctypes as C
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('audit', Path(__file__).resolve().parents[1] / 'tools/hogan_cleanup_verify.py')
verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(verify)


class Fixture:
    """faults: names of the changes to make to an otherwise exact store.

    missing_history  blue's entry (9, not the newest) is not written
    missing_newest   red's entry (10, the newest) is not written
    walked           purged object 1 has no records at all
    partial          purged object 1 has no metadata record
    blue_carrier     object 3, with tag blue and an ID below blue's
                     generation, is in the ledger and on disk
    missing_whole, bad_length, bad_body, cancelled_primary: as named
    """
    def __init__(self, directory, fault=None):
        faults = {fault} if isinstance(fault, str) else set(fault or ())
        self.path = Path(directory) / 'store'
        self.ledger = Path(directory) / 'ledger.jsonl'
        self.lib = verify.rocksdb_library()
        p = C.c_void_p
        self.bind('options_create', p, [])
        self.bind('options_set_create_if_missing', None, [p, C.c_ubyte])
        self.bind('options_set_create_missing_column_families', None, [p, C.c_ubyte])
        self.bind('open_column_families', p, [p, C.c_char_p, C.c_int, C.POINTER(C.c_char_p), C.POINTER(p), C.POINTER(p), C.POINTER(p)])
        self.bind('writeoptions_create', p, [])
        self.bind('writeoptions_set_sync', None, [p, C.c_ubyte])
        self.bind('put_cf', None, [p, p, p, C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t, C.POINTER(p)])
        self.bind('column_family_handle_destroy', None, [p])
        self.bind('close', None, [p])
        self.bind('writeoptions_destroy', None, [p])
        self.bind('options_destroy', None, [p])
        opt = self.options_create()
        self.options_set_create_if_missing(opt, 1)
        self.options_set_create_missing_column_families(opt, 1)
        count = len(verify.FAMILIES)
        names = (C.c_char_p * count)(*(n.encode() for n in verify.FAMILIES))
        handles = (p * count)()
        options = (p * count)(*([opt] * count))
        error = p()
        db = self.open_column_families(opt, str(self.path).encode(), count, names, options, handles, C.byref(error))
        assert db and not error.value
        wopt = self.writeoptions_create()
        self.writeoptions_set_sync(wopt, 1)
        def put(family, key, value):
            self.put_cf(db, wopt, handles[verify.FAMILIES.index(family)], key, len(key), value, len(value), C.byref(error))
            assert not error.value
        self.items = [
            {'id': 1, 'state': 'retained', 'version': 'v0', 'tags': ['shared', 'red', 'third']},
            {'id': 2, 'state': 'deleted', 'version': 'replaced-v0', 'tags': ['shared', 'blue', 'third', 'fourth']},
            {'id': 11, 'state': 'retained', 'version': 'replacement-v1', 'tags': ['shared', 'blue', 'third', 'fourth']},
            {'id': 12, 'state': 'cancelled', 'version': 'cancelled', 'tags': ['shared', 'cancel', 'third']},
            {'id': 13, 'state': 'failed', 'version': 'failed-save', 'tags': ['shared', 'failed', 'third', 'fourth']},
        ]
        if 'blue_carrier' in faults:
            self.items.append({'id': 3, 'state': 'retained', 'version': 'blue-old', 'tags': ['blue', 'third']})
        put('default', b'tag_gen_floor', bytes(8))
        put('default', b'tag_gen_high', (10).to_bytes(8, 'big'))
        unwritten = {'blue' if 'missing_history' in faults else None, 'red' if 'missing_newest' in faults else None}
        for tag, generation in [('red', 10), ('blue', 9)]:
            if tag not in unwritten:
                put('tag_gen', verify.digest(tag), generation.to_bytes(8, 'big'))
        for item in self.items:
            body = ('object:' + item['version']).encode()
            item['body_sha256'] = hashlib.sha256(body).hexdigest()
            oid = item['id'].to_bytes(8, 'big')
            primary = item['state'] == 'retained' or 'cancelled_primary' in faults and item['state'] == 'cancelled'
            if primary and not ('missing_whole' in faults and item['id'] == 11 or
                                'walked' in faults and item['id'] == 1):
                if not ('partial' in faults and item['id'] == 1):
                    meta = struct.pack('<IHHdfffId', 0x354d4748, 5, 0, 1.0, 3600, 0, 0, 0, 0.0)
                    put('meta', oid, meta)
                fixed = bytearray(64)
                struct.pack_into('<IH', fixed, 0, 0x35464748, 5)
                fixed[40:48] = (len(body) + (1 if 'bad_length' in faults and item['id'] == 11 else 0)).to_bytes(8, 'big')
                fixed[59] = 1
                packed = b'\x01\x01' + len(item['tags']).to_bytes(2, 'big') + b''.join(sorted(verify.digest(t) for t in item['tags']))
                put('fixed', oid, bytes(fixed) + packed)
                attr = struct.pack('<IHHII', 0x35414748, 5, 0, 0, 0) + bytes(40)
                put('body', oid, attr + (b'wrong-version' if 'bad_body' in faults and item['id'] == 11 else body))
        for handle in handles:
            self.column_family_handle_destroy(handle)
        self.close(db)
        self.writeoptions_destroy(wopt)
        self.options_destroy(opt)
        self.write_ledger('covered')

    def bind(self, name, result, args):
        function = getattr(self.lib, 'rocksdb_' + name)
        function.restype, function.argtypes = result, args
        setattr(self, name, function)

    def write_ledger(self, boundary):
        store = verify.Store(self.path)
        try:
            header = {'type': 'checkpoint', 'store': 'fixture-incarnation', **store.identity(),
                      'boundary': boundary, 'witness': 'fixture-independent-commit-cut',
                      'floor': 0, 'high': 10}
        finally:
            store.close_all()
        with self.ledger.open('w') as out:
            for item in [header, {'type': 'generation', 'tag': 'red', 'generation': 10},
                         {'type': 'generation', 'tag': 'blue', 'generation': 9}, *self.items]:
                out.write(json.dumps(item) + '\n')

    def run(self, walk=None):
        command = [sys.executable, str(Path(verify.__file__)), str(self.path), '--ledger', str(self.ledger), '--store-id', 'fixture-incarnation']
        if walk is not None:
            command += ['--walk', walk]
        process = subprocess.run(command, text=True, capture_output=True, timeout=20)
        if not process.stdout:
            raise AssertionError(process.stderr)
        return process.returncode, json.loads(process.stdout)


class AuditTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)

    def fixture(self, fault=None):
        return Fixture(self.temp.name, fault)

    def test_exact_three_four_tags_replacement_cancellation_failed_save(self):
        code, report = self.fixture().run()
        self.assertEqual(code, 0, report)
        self.assertEqual(report['invalidated_primaries'], 1)
        self.assertEqual(report['valid_primaries'], 1)

    def test_faults_cannot_pass(self):
        for fault, error in [('missing_history', 'history_mismatch'), ('missing_whole', 'missing_primary'),
                             ('bad_length', 'primary_length_mismatch'), ('bad_body', 'body_version_mismatch'),
                             ('cancelled_primary', 'unexpected_primary')]:
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as directory:
                code, report = Fixture(directory, fault).run()
                self.assertEqual(code, 1, report)
                self.assertIn(error, report['errors'])

    def test_walker_store_passes_only_when_told(self):
        # Object 1 is purged by red and gone; blue's entry is gone and no
        # object on disk carries blue below 9.
        for walk, errors in [('on', set()), ('kill', {'history_mismatch'}),
                             ('count', {'history_mismatch', 'missing_primary'}),
                             ('off', {'history_mismatch', 'missing_primary'}),
                             (None, {'history_mismatch', 'missing_primary'})]:
            with self.subTest(walk=walk), tempfile.TemporaryDirectory() as directory:
                code, report = Fixture(directory, ('walked', 'missing_history')).run(walk)
                self.assertEqual(set(report['errors']), errors, report)
                self.assertEqual(code, 1 if errors else 0, report)
                if not errors:
                    self.assertEqual(report['purged_absent'], 1)
                    self.assertEqual(report['history_retired'], 1)
                    self.assertEqual(report['invalidated_primaries'], 0)
                    self.assertEqual(report['valid_primaries'], 1)
        with tempfile.TemporaryDirectory() as directory:
            code, report = Fixture(directory, 'walked').run('kill')
            self.assertEqual(code, 0, report)
            self.assertEqual(report['purged_absent'], 1)
            self.assertEqual(report['history_retired'], 0)

    def test_walker_faults_cannot_pass(self):
        for faults, walk, error in [
                # An object on disk still carries blue below its generation.
                (('blue_carrier', 'missing_history'), 'on', 'history_still_needed'),
                (('missing_whole',), 'on', 'missing_primary'),
                (('partial',), 'on', 'missing_primary'),
                (('walked', 'missing_history'), 'kill', 'history_mismatch'),
                (('cancelled_primary',), 'on', 'unexpected_primary')]:
            with self.subTest(faults=faults, walk=walk), tempfile.TemporaryDirectory() as directory:
                code, report = Fixture(directory, faults).run(walk)
                self.assertEqual(code, 1, report)
                self.assertIn(error, report['errors'])
        with tempfile.TemporaryDirectory() as directory:
            code, report = Fixture(directory, ('blue_carrier', 'missing_history')).run('on')
            self.assertEqual(report['samples']['history_still_needed'],
                             ['tag blue generation 9 is gone from the history, but object 3 on disk '
                              'carries it below that generation'])
            self.assertEqual(report['history_retired'], 0)
        with tempfile.TemporaryDirectory() as directory:
            code, report = Fixture(directory, 'missing_newest').run('on')
            self.assertEqual(code, 2, report)
            self.assertIn('high-water mark', report['fatal'])

    def test_unknown_walk_is_refused(self):
        fixture = self.fixture()
        command = [sys.executable, str(Path(verify.__file__)), str(fixture.path), '--ledger', str(fixture.ledger),
                   '--store-id', 'fixture-incarnation', '--walk', 'sometimes']
        self.assertEqual(subprocess.run(command, capture_output=True, timeout=20).returncode, 2)

    def test_checkpoint_mismatch_is_fatal(self):
        fixture = self.fixture()
        lines = fixture.ledger.read_text().splitlines()
        header = json.loads(lines[0])
        header['sequence'] += 1
        fixture.ledger.write_text('\n'.join([json.dumps(header), *lines[1:]]) + '\n')
        code, report = fixture.run()
        self.assertEqual(code, 2)
        self.assertIn('checkpoint mismatch', report['fatal'])

    def test_external_store_incarnation_mismatch_is_fatal(self):
        fixture = self.fixture()
        fixture.ledger.write_text(fixture.ledger.read_text().replace('fixture-incarnation', 'another-incarnation'))
        code, report = fixture.run()
        self.assertEqual(code, 2)
        self.assertIn('store incarnation', report['fatal'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
