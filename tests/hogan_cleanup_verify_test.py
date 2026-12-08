#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Independent RocksDB fixtures for exact cleanup audit failure detection."""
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
    def __init__(self, directory, fault=None):
        self.path = Path(directory) / 'store'
        self.ledger = Path(directory) / 'ledger.jsonl'
        self.lib = C.CDLL('librocksdb.so')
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
        names = (C.c_char_p * 7)(*(n.encode() for n in verify.FAMILIES))
        handles = (p * 7)()
        options = (p * 7)(*([opt] * 7))
        error = p()
        db = self.open_column_families(opt, str(self.path).encode(), 7, names, options, handles, C.byref(error))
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
        put('default', b'tag_gen_floor', bytes(8))
        put('default', b'tag_gen_high', (10).to_bytes(8, 'big'))
        for tag, generation in [('red', 10), ('blue', 9)]:
            if fault != 'missing_history' or tag != 'blue':
                put('tag_gen', verify.digest(tag), generation.to_bytes(8, 'big'))
        for item in self.items:
            body = ('object:' + item['version']).encode()
            item['body_sha256'] = hashlib.sha256(body).hexdigest()
            oid = item['id'].to_bytes(8, 'big')
            primary = item['state'] == 'retained' or fault == 'cancelled_primary' and item['state'] == 'cancelled'
            if primary and not (fault == 'missing_whole' and item['id'] == 11):
                meta = struct.pack('<IHHdfffId', 0x354d4748, 5, 0, 1.0, 3600, 0, 0, 0, 0.0)
                put('meta', oid, meta)
                fixed = bytearray(64)
                struct.pack_into('<IH', fixed, 0, 0x35464748, 5)
                fixed[40:48] = (len(body) + (1 if fault == 'bad_length' and item['id'] == 11 else 0)).to_bytes(8, 'big')
                fixed[59] = 1
                packed = b'\x01\x01' + len(item['tags']).to_bytes(2, 'big') + b''.join(sorted(verify.digest(t) for t in item['tags']))
                put('fixed', oid, bytes(fixed) + packed)
                attr = struct.pack('<IHHII', 0x35414748, 5, 0, 0, 0) + bytes(40)
                put('body', oid, attr + (b'wrong-version' if fault == 'bad_body' and item['id'] == 11 else body))
            indexed = item['state'] == 'retained' or fault in ('orphans', 'asymmetric') and item['state'] == 'deleted'
            if indexed:
                for tag in item['tags']:
                    if fault == 'missing_membership' and item['id'] == 11 and tag == 'fourth':
                        continue
                    data = tag.encode()
                    put('tag_objects', b'T' + len(data).to_bytes(4, 'big') + data + oid, b'')
                    if not (fault == 'asymmetric' and item['id'] == 2 and tag == 'fourth'):
                        put('object_tags', b'O' + oid + len(data).to_bytes(4, 'big') + data, b'')
        if fault == 'malformed_index':
            put('tag_objects', b'bad', b'')
        for handle in handles:
            self.column_family_handle_destroy(handle)
        self.close(db)
        self.writeoptions_destroy(wopt)
        self.options_destroy(opt)
        self.write_ledger('intermediate' if fault in ('orphans', 'asymmetric') else 'covered')

    def bind(self, name, result, args):
        function = getattr(self.lib, 'rocksdb_' + name)
        function.restype, function.argtypes = result, args
        setattr(self, name, function)

    def write_ledger(self, boundary):
        store = verify.Store(self.path)
        try:
            header = {'type': 'checkpoint', 'store': 'fixture-incarnation', **store.identity(),
                      'boundary': boundary, 'witness': 'fixture-independent-commit-and-cleanup-cut',
                      'index_enabled': True, 'floor': 0, 'high': 10}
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
        self.assertEqual(report['memberships'], {'object_tags': 7, 'tag_objects': 7})

    def test_orphans_are_separate_from_invalidated_primaries(self):
        fixture = self.fixture('orphans')
        code, report = fixture.run()
        self.assertEqual(code, 0, report)
        self.assertEqual(report['tag_objects_orphans'], 4)
        self.assertEqual(report['invalidated_primaries'], 1)
        fixture.write_ledger('covered')
        code, report = fixture.run()
        self.assertEqual(code, 1, report)
        self.assertEqual(report['errors']['object_tags_orphans'], 4)

    def test_faults_cannot_pass(self):
        for fault, error in [('missing_history', 'history_mismatch'), ('missing_whole', 'missing_primary'),
                             ('missing_membership', 'missing_live_membership'), ('bad_length', 'primary_length_mismatch'),
                             ('bad_body', 'body_version_mismatch'), ('cancelled_primary', 'unexpected_primary'),
                             ('asymmetric', 'asymmetric_membership'), ('malformed_index', 'malformed_membership')]:
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as directory:
                code, report = Fixture(directory, fault).run()
                self.assertEqual(code, 1, report)
                self.assertIn(error, report['errors'])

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
