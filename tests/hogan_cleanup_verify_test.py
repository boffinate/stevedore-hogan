#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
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
    partial          purged object 1 has no metadata record
    missing_whole, bad_length, bad_body, cancelled_primary: as named
    split            object 11's body is in two pieces (not a fault)
    lost_first, lost_last: the same without the one piece
    orphan_piece     deleted object 2 has left one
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
        piece = 1 << 20
        if 'missing_marker' not in faults:
            put('default', b'piece', piece.to_bytes(8, 'big'))
        put('default', b'tag_gen_floor', bytes(8))
        put('default', b'tag_gen_high', (10).to_bytes(8, 'big'))
        unwritten = {'blue' if 'missing_history' in faults else None, 'red' if 'missing_newest' in faults else None}
        for tag, generation in [('red', 10), ('blue', 9)]:
            if tag not in unwritten:
                put('tag_gen', verify.digest(tag), generation.to_bytes(8, 'big'))
        for item in self.items:
            body = ('object:' + item['version']).encode()
            split = item['id'] == 11 and faults & {'split', 'lost_first', 'lost_last', 'shifted', 'too_small', 'inline'}
            if split and 'too_small' not in faults:
                body = bytes(piece) + body
            item['body_sha256'] = hashlib.sha256(body).hexdigest()
            oid = item['id'].to_bytes(8, 'big')
            primary = item['state'] == 'retained' or 'cancelled_primary' in faults and item['state'] == 'cancelled'
            if primary and not ('missing_whole' in faults and item['id'] == 11):
                if not ('partial' in faults and item['id'] == 1):
                    meta = struct.pack('<IHHdfffId', 0x364d4748, 6, 0, 1.0, 3600, 0, 0, 0, 0.0)
                    put('meta', oid, meta)
                fixed = bytearray(64)
                struct.pack_into('<IH', fixed, 0, 0x36464748, 6)
                fixed[40:48] = (len(body) + (1 if 'bad_length' in faults and item['id'] == 11 else 0)).to_bytes(8, 'big')
                fixed[59] = 1
                packed = b'\x01\x01' + len(item['tags']).to_bytes(2, 'big') + b''.join(sorted(verify.digest(t) for t in item['tags']))
                put('fixed', oid, bytes(fixed) + packed)
                attr = struct.pack('<IHHII', 0x36414748, 6, 0, 0, 0) + bytes(40)
                content = b'wrong-version' if 'bad_body' in faults and item['id'] == 11 else body
                if split and 'inline' not in faults:
                    boundary = 12 if 'too_small' in faults else piece - int('shifted' in faults)
                    put('body', oid, attr)
                    if 'lost_first' not in faults:
                        put('body', oid + bytes(4), content[:boundary])
                    if 'lost_last' not in faults:
                        put('body', oid + (1).to_bytes(4, 'big'), content[boundary:])
                else:
                    put('body', oid, attr + content)
        if 'orphan_piece' in faults:
            put('body', (2).to_bytes(8, 'big') + bytes(4), b'left')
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

    def run(self):
        command = [sys.executable, str(Path(verify.__file__)), str(self.path), '--ledger', str(self.ledger), '--store-id', 'fixture-incarnation']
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

    def test_split_body(self):
        code, report = self.fixture('split').run()
        self.assertEqual(code, 0, report)
        self.assertEqual(report['valid_primaries'], 1)

    def test_piece_layout_must_be_readable_even_when_the_hash_matches(self):
        for fault in ('shifted', 'too_small', 'inline'):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as directory:
                code, report = Fixture(directory, fault).run()
                self.assertEqual(code, 1, report)
                self.assertIn('piece_size_mismatch', report['errors'])
                self.assertNotIn('body_version_mismatch', report['errors'])
        code, report = self.fixture('missing_marker').run()
        self.assertEqual(code, 2)
        self.assertIn('missing piece size', report['fatal'])

    def test_faults_cannot_pass(self):
        for fault, error in [('missing_history', 'history_mismatch'), ('missing_whole', 'missing_primary'),
                             ('partial', 'missing_primary'), ('bad_length', 'primary_length_mismatch'),
                             ('bad_body', 'body_version_mismatch'), ('cancelled_primary', 'unexpected_primary'),
                             ('lost_first', 'missing_piece'), ('lost_last', 'primary_length_mismatch'),
                             ('orphan_piece', 'orphan_piece')]:
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as directory:
                code, report = Fixture(directory, fault).run()
                self.assertEqual(code, 1, report)
                self.assertIn(error, report['errors'])
        with tempfile.TemporaryDirectory() as directory:
            code, report = Fixture(directory, 'missing_newest').run()
            self.assertEqual(code, 2, report)
            self.assertIn('high-water mark', report['fatal'])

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
