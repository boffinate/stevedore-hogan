#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Audit a stopped format-5 store against an external, checkpoint-bound ledger."""
import argparse
import ctypes as C
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import struct
import tempfile

FAMILIES = ('default', 'meta', 'fixed', 'body', 'tag_objects', 'object_tags', 'tag_gen')
TOKEN = re.compile(r"^[!#$%&'*+.^_`|~0-9A-Za-z-]+$")
MASK = (1 << 64) - 1


def mix(n):
    n = ((n ^ (n >> 30)) * 0xbf58476d1ce4e5b9) & MASK
    n = ((n ^ (n >> 27)) * 0x94d049bb133111eb) & MASK
    return n ^ (n >> 31)


def digest(tag):
    data = tag.encode('ascii')
    a, b = 0xcbf29ce484222325, 0x9e3779b97f4a7c15
    for i, byte in enumerate(data):
        a = ((a ^ byte) * 0x100000001b3) & MASK
        b = mix(b ^ (byte + i))
    return struct.pack('>QQ', mix(a ^ len(data)), mix(b ^ (len(data) << 1)))


def object_id(value):
    if type(value) is not int or not 0 < value < MASK:
        raise ValueError('object ID must be an integer in [1, UINT64_MAX)')
    return value.to_bytes(8, 'big')


class Store:
    """Use RocksDB's C API without linking any Hogan parser or collector."""
    def __init__(self, path):
        self.path = Path(path).resolve(strict=True)
        # Read-only RocksDB opens do not exclude a live writer. The audit must
        # keep the same POSIX lock a serving process would need throughout.
        self.lock = open(self.path / 'LOCK', 'r+b')
        try:
            fcntl.lockf(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            self.lock.close()
            raise ValueError('database is in use; stop the cache before auditing')
        self.lib = C.CDLL('librocksdb.so')
        self.db = self.snapshot = self.ro = self.opt = None
        self.handles = (C.c_void_p * len(FAMILIES))()
        p, z = C.c_void_p, C.c_size_t
        self.bind('options_create', p, [])
        self.bind('options_destroy', None, [p])
        self.bind('open_for_read_only_column_families', p,
                  [p, C.c_char_p, C.c_int, C.POINTER(C.c_char_p), C.POINTER(p), C.POINTER(p), C.c_ubyte, C.POINTER(p)])
        self.bind('close', None, [p])
        self.bind('column_family_handle_destroy', None, [p])
        self.bind('create_snapshot', p, [p])
        self.bind('release_snapshot', None, [p, p])
        self.bind('readoptions_create', p, [])
        self.bind('readoptions_destroy', None, [p])
        self.bind('readoptions_set_snapshot', None, [p, p])
        self.bind('readoptions_set_fill_cache', None, [p, C.c_ubyte])
        self.bind('create_iterator_cf', p, [p, p, p])
        self.bind('iter_seek_to_first', None, [p])
        self.bind('iter_valid', C.c_ubyte, [p])
        self.bind('iter_next', None, [p])
        self.bind('iter_key', p, [p, C.POINTER(z)])
        self.bind('iter_value', p, [p, C.POINTER(z)])
        self.bind('iter_get_error', None, [p, C.POINTER(p)])
        self.bind('iter_destroy', None, [p])
        self.bind('free', None, [p])
        self.bind('get_latest_sequence_number', C.c_uint64, [p])
        self.bind('property_value_cf', p, [p, p, C.c_char_p])
        try:
            self.opt = self.options_create()
            names = (C.c_char_p * len(FAMILIES))(*(x.encode() for x in FAMILIES))
            opts = (p * len(FAMILIES))(*([self.opt] * len(FAMILIES)))
            error = p()
            self.db = self.open_for_read_only_column_families(
                self.opt, os.fsencode(self.path), len(FAMILIES), names, opts, self.handles, 0, C.byref(error))
            self.check_error(error)
            if not self.db:
                raise ValueError('RocksDB open returned no database')
            self.snapshot = self.create_snapshot(self.db)
            self.ro = self.readoptions_create()
            self.readoptions_set_snapshot(self.ro, self.snapshot)
            self.readoptions_set_fill_cache(self.ro, 0)
        except Exception:
            self.close_all()
            raise

    def bind(self, name, result, args):
        fun = getattr(self.lib, 'rocksdb_' + name)
        fun.restype, fun.argtypes = result, args
        setattr(self, name, fun)

    def check_error(self, error):
        if error.value:
            message = C.string_at(error.value).decode(errors='replace')
            self.free(error)
            raise ValueError(message)

    def rows(self, family):
        it = self.create_iterator_cf(self.db, self.ro, self.handles[FAMILIES.index(family)])
        try:
            self.iter_seek_to_first(it)
            while self.iter_valid(it):
                size = C.c_size_t()
                ptr = self.iter_key(it, C.byref(size))
                key = C.string_at(ptr, size.value)
                ptr = self.iter_value(it, C.byref(size))
                yield key, C.string_at(ptr, size.value)
                self.iter_next(it)
            error = C.c_void_p()
            self.iter_get_error(it, C.byref(error))
            self.check_error(error)
        finally:
            self.iter_destroy(it)

    def identity(self):
        current = (self.path / 'CURRENT').read_bytes()
        manifest = self.path / current.decode().strip()
        if manifest.parent != self.path or not manifest.name.startswith('MANIFEST-'):
            raise ValueError('invalid CURRENT manifest reference')
        content = hashlib.sha256()
        for path in sorted(self.path.iterdir()):
            if path.name in ('CURRENT', 'IDENTITY') or path.name.startswith(('MANIFEST-', 'OPTIONS-')) or path.suffix in ('.sst', '.blob', '.log'):
                file_hash = hashlib.sha256()
                with path.open('rb') as source:
                    for block in iter(lambda: source.read(1024 * 1024), b''):
                        file_hash.update(block)
                content.update(path.name.encode() + b'\0' + file_hash.digest())
        return {'sequence': self.get_latest_sequence_number(self.db),
                'checkpoint_sha256': content.hexdigest(),
                'identity_sha256': hashlib.sha256((self.path / 'IDENTITY').read_bytes()).hexdigest(),
                'manifest_sha256': hashlib.sha256(current + manifest.read_bytes()).hexdigest()}

    def space(self):
        allocated = sum(p.stat().st_blocks * 512 for p in self.path.iterdir() if p.is_file())
        fs = os.statvfs(self.path)
        props = {}
        for name, handle in zip(FAMILIES, self.handles):
            props[name] = {}
            for key in ('estimate-live-data-size', 'total-sst-files-size', 'live-sst-files-size', 'total-blob-file-size'):
                ptr = self.property_value_cf(self.db, handle, ('rocksdb.' + key).encode())
                if ptr:
                    props[name][key] = C.string_at(ptr).decode()
                    self.free(ptr)
        return {'allocated_directory_bytes': allocated, 'filesystem_available_bytes': fs.f_bavail * fs.f_frsize,
                'rocksdb_estimates': props}

    def close_all(self):
        if self.ro:
            self.readoptions_destroy(self.ro)
        if self.snapshot:
            self.release_snapshot(self.db, self.snapshot)
        for handle in self.handles:
            if handle:
                self.column_family_handle_destroy(handle)
        if self.db:
            self.close(self.db)
        if self.opt:
            self.options_destroy(self.opt)
        self.lock.close()


def fixed_record(value):
    if len(value) < 68:
        raise ValueError('short fixed record')
    magic, version = struct.unpack_from('<IH', value)
    vary = struct.unpack_from('<H', value, 56)[0]
    body_length = int.from_bytes(value[40:48], 'big')
    attr_length = struct.unpack_from('<I', value, 60)[0]
    payload = value[64 + vary:]
    if magic != 0x35464748 or version != 5 or len(payload) < 4:
        raise ValueError('unsupported or malformed fixed record')
    count = int.from_bytes(payload[2:4], 'big')
    if payload[:2] != bytes((1, int(count > 0))) or len(payload) != 4 + 16 * count:
        raise ValueError('malformed packed tags')
    tags = [payload[n:n+16] for n in range(4, len(payload), 16)]
    if tags != sorted(set(tags)) or value[59] != int(bool(count)):
        raise ValueError('unsorted, repeated or inconsistent packed tags')
    return body_length, attr_length, tags


def audit(store, ledger_path, store_id):
    result = {'schema': 1, 'store': store_id, **store.identity(), 'errors': {}, 'samples': {}}
    def problem(kind, detail):
        result['errors'][kind] = result['errors'].get(kind, 0) + 1
        examples = result['samples'].setdefault(kind, [])
        if len(examples) < 8:
            examples.append(str(detail))
    with tempfile.TemporaryDirectory(prefix='hogan-cleanup-audit-') as tmp:
        sql = sqlite3.connect(str(Path(tmp) / 'audit.db'))
        try:
            sql.executescript('''
                PRAGMA journal_mode=OFF;
                PRAGMA synchronous=OFF;
                PRAGMA cache_size=-16384;
                CREATE TABLE expected(id BLOB PRIMARY KEY, state TEXT, version TEXT, hash TEXT, tags TEXT);
                CREATE TABLE wanted(id BLOB, tag BLOB, PRIMARY KEY(id,tag));
                CREATE TABLE primary_rows(id BLOB, family TEXT, PRIMARY KEY(id,family));
                CREATE TABLE membership(direction TEXT, id BLOB, tag BLOB, PRIMARY KEY(direction,id,tag));
                CREATE TABLE history(digest BLOB PRIMARY KEY, generation BLOB);
                CREATE TABLE expected_history(digest BLOB PRIMARY KEY, generation BLOB);
                CREATE TABLE lengths(id BLOB PRIMARY KEY, fixed_body INTEGER, fixed_attr INTEGER, actual_body INTEGER, actual_attr INTEGER);
            ''')
            sha = hashlib.sha256()
            with open(ledger_path, 'rb') as ledger:
                first = next(ledger)
                sha.update(first)
                checkpoint = json.loads(first)
                if checkpoint.get('type') != 'checkpoint' or checkpoint.get('store') != store_id:
                    raise ValueError('ledger must name the selected external store incarnation')
                for key in ('sequence', 'manifest_sha256', 'identity_sha256', 'checkpoint_sha256'):
                    if checkpoint.get(key) != result[key]:
                        raise ValueError('ledger checkpoint mismatch: ' + key)
                if checkpoint.get('boundary') not in ('intermediate', 'covered') or not checkpoint.get('witness'):
                    raise ValueError('ledger needs a boundary and external coverage witness')
                if type(checkpoint.get('index_enabled')) is not bool:
                    raise ValueError('ledger must state index_enabled')
                expected_floor = checkpoint['floor']
                expected_high = checkpoint['high']
                if (type(expected_floor) is not int or type(expected_high) is not int or
                        not 0 <= expected_floor <= expected_high < MASK):
                    raise ValueError('ledger needs independent floor and high witnesses')
                for line in ledger:
                    sha.update(line)
                    item = json.loads(line)
                    if item.get('type') == 'generation':
                        tag = item['tag']
                        if not isinstance(tag, str) or not TOKEN.fullmatch(tag):
                            raise ValueError('invalid generation witness tag')
                        generation = object_id(item['generation'])
                        sql.execute('INSERT INTO expected_history VALUES(?,?)', (digest(tag), generation))
                        continue
                    oid = object_id(item['id'])
                    tags = item['tags']
                    if (not isinstance(tags, list) or any(not isinstance(t, str) or not TOKEN.fullmatch(t) for t in tags)
                            or len(set(tags)) != len(tags)):
                        raise ValueError('ledger tags must be distinct RFC tokens')
                    if item['state'] not in ('retained', 'deleted', 'failed', 'cancelled'):
                        raise ValueError('unrecognized ledger state')
                    if not isinstance(item['version'], str) or not item['version'] or not re.fullmatch('[0-9a-f]{64}', item['body_sha256']):
                        raise ValueError('ledger needs version and body_sha256')
                    sql.execute('INSERT INTO expected VALUES(?,?,?,?,?)',
                                (oid, item['state'], item['version'], item['body_sha256'], json.dumps(tags)))
                    if item['state'] in ('retained', 'deleted') and checkpoint['index_enabled']:
                        sql.executemany('INSERT INTO wanted VALUES(?,?)', ((oid, t.encode('ascii')) for t in tags))
            result['ledger_sha256'] = sha.hexdigest()
            result['boundary'] = checkpoint['boundary']
            result['coverage_witness'] = checkpoint['witness']
            floor = high = None
            for key, value in store.rows('default'):
                if key in (b'tag_gen_floor', b'tag_gen_high'):
                    if len(value) != 8:
                        raise ValueError('malformed durable history boundary')
                    if key == b'tag_gen_floor':
                        floor = int.from_bytes(value, 'big')
                    else:
                        high = int.from_bytes(value, 'big')
            for key, value in store.rows('tag_gen'):
                if len(key) != 16 or len(value) != 8 or int.from_bytes(value, 'big') in (0, MASK):
                    raise ValueError('malformed durable generation')
                sql.execute('INSERT INTO history VALUES(?,?)', (key, value))
            history_count = sql.execute('SELECT count(*) FROM history').fetchone()[0]
            if (floor is None) != (high is None) or (history_count and high is None):
                raise ValueError('incomplete durable history boundaries')
            if high == 0:
                raise ValueError('persisted zero history high-water mark')
            floor, high = floor or 0, high or 0
            if floor > high or high == MASK or floor != expected_floor or high != expected_high:
                raise ValueError('invalid durable history boundaries')
            max_generation = 0
            for (generation,) in sql.execute('SELECT generation FROM history'):
                max_generation = max(max_generation, int.from_bytes(generation, 'big'))
                if not floor < int.from_bytes(generation, 'big') <= high:
                    raise ValueError('generation outside durable boundaries')
            if max_generation != high:
                raise ValueError('history high-water mark does not match retained rows or floor')
            for side, other in (('history', 'expected_history'), ('expected_history', 'history')):
                for key, value in sql.execute(f'SELECT digest,generation FROM {side} EXCEPT SELECT digest,generation FROM {other}'):
                    problem('history_mismatch', side + ':' + key.hex() + ':' + value.hex())
            result.update(history_rows=history_count, floor=floor, high=high)
            invalidated = retained = 0
            for family in ('meta', 'fixed', 'body'):
                for key, value in store.rows(family):
                    if len(key) != 8 or int.from_bytes(key, 'big') in (0, MASK):
                        problem('malformed_primary', family + ':' + key.hex())
                        continue
                    sql.execute('INSERT INTO primary_rows VALUES(?,?)', (key, family))
                    expected = sql.execute('SELECT state,hash,tags FROM expected WHERE id=?', (key,)).fetchone()
                    if expected is None or expected[0] != 'retained':
                        problem('unexpected_primary', family + ':' + str(int.from_bytes(key, 'big')))
                    try:
                        if family == 'meta':
                            if len(value) != 40 or struct.unpack_from('<IH', value) != (0x354d4748, 5):
                                raise ValueError('malformed metadata')
                        elif family == 'fixed':
                            body_length, attr_length, packed = fixed_record(value)
                            sql.execute('INSERT INTO lengths(id,fixed_body,fixed_attr) VALUES(?,?,?) ON CONFLICT(id) DO UPDATE SET fixed_body=excluded.fixed_body,fixed_attr=excluded.fixed_attr', (key, body_length, attr_length))
                            if expected and packed != sorted(digest(t) for t in json.loads(expected[2])):
                                problem('fixed_tags_mismatch', int.from_bytes(key, 'big'))
                            stale = int.from_bytes(key, 'big') < floor
                            for tag in packed:
                                row = sql.execute('SELECT generation FROM history WHERE digest=?', (tag,)).fetchone()
                                stale |= row is not None and key < row[0]
                            invalidated += int(stale)
                            retained += int(not stale)
                        else:
                            if len(value) < 56 or struct.unpack_from('<IH', value) != (0x35414748, 5):
                                raise ValueError('malformed body header')
                            headers, esi = struct.unpack_from('<II', value, 8)
                            if 56 + headers + esi > len(value):
                                raise ValueError('short body attributes')
                            body_hash = hashlib.sha256(value[56 + headers + esi:]).hexdigest()
                            sql.execute('INSERT INTO lengths(id,actual_body,actual_attr) VALUES(?,?,?) ON CONFLICT(id) DO UPDATE SET actual_body=excluded.actual_body,actual_attr=excluded.actual_attr', (key, len(value) - 56 - headers - esi, headers + esi))
                            if expected and body_hash != expected[1]:
                                problem('body_version_mismatch', int.from_bytes(key, 'big'))
                    except ValueError as exc:
                        problem('malformed_primary', family + ':' + key.hex() + ':' + str(exc))
            for (oid,) in sql.execute("SELECT id FROM expected WHERE state='retained' AND (SELECT count(*) FROM primary_rows p WHERE p.id=expected.id) != 3"):
                problem('missing_primary', int.from_bytes(oid, 'big'))
            for (oid,) in sql.execute('SELECT id FROM lengths WHERE fixed_body != actual_body OR fixed_attr != actual_attr'):
                problem('primary_length_mismatch', int.from_bytes(oid, 'big'))
            for family in ('tag_objects', 'object_tags'):
                for key, value in store.rows(family):
                    try:
                        if len(key) < 14 or value:
                            raise ValueError('short key or nonempty value')
                        if family == 'tag_objects':
                            size = int.from_bytes(key[1:5], 'big')
                            tag, oid = key[5:-8], key[-8:]
                            valid = key[0] == 0x54 and size == len(tag)
                        else:
                            size = int.from_bytes(key[9:13], 'big')
                            oid, tag = key[1:9], key[13:]
                            valid = key[0] == 0x4f and size == len(tag)
                        if not valid or not TOKEN.fullmatch(tag.decode('ascii')) or int.from_bytes(oid, 'big') in (0, MASK):
                            raise ValueError('malformed membership')
                        sql.execute('INSERT INTO membership VALUES(?,?,?)', (family, oid, tag))
                    except (ValueError, UnicodeError) as exc:
                        problem('malformed_membership', family + ':' + key.hex() + ':' + str(exc))
            for family in ('tag_objects', 'object_tags'):
                params = (family,)
                orphan_count = sql.execute("SELECT count(*) FROM membership m WHERE direction=? AND NOT EXISTS (SELECT 1 FROM primary_rows p WHERE p.id=m.id AND family='meta')", params).fetchone()[0]
                result[family + '_orphans'] = orphan_count
                if orphan_count and checkpoint['boundary'] == 'covered':
                    result['errors'][family + '_orphans'] = orphan_count
                for oid, tag in sql.execute('SELECT id,tag FROM membership WHERE direction=? EXCEPT SELECT id,tag FROM wanted', params):
                    problem('unexpected_membership', family + ':' + str(int.from_bytes(oid, 'big')) + ':' + repr(tag))
                for oid, tag in sql.execute("SELECT w.id,w.tag FROM wanted w JOIN expected e ON e.id=w.id WHERE e.state='retained' EXCEPT SELECT id,tag FROM membership WHERE direction=?", params):
                    problem('missing_live_membership', family + ':' + str(int.from_bytes(oid, 'big')) + ':' + repr(tag))
            for left, right in (('tag_objects', 'object_tags'), ('object_tags', 'tag_objects')):
                for oid, tag in sql.execute('SELECT id,tag FROM membership WHERE direction=? EXCEPT SELECT id,tag FROM membership WHERE direction=?', (left, right)):
                    problem('asymmetric_membership', left + ':' + str(int.from_bytes(oid, 'big')) + ':' + repr(tag))
            result['invalidated_primaries'] = invalidated
            result['valid_primaries'] = retained
            result['memberships'] = dict(sql.execute('SELECT direction,count(*) FROM membership GROUP BY direction'))
            result['ledger_states'] = dict(sql.execute('SELECT state,count(*) FROM expected GROUP BY state'))
            result['space'] = store.space()
        finally:
            sql.close()
    result['ok'] = not result['errors']
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('database', help='stopped, exclusively held store or immutable checkpoint')
    parser.add_argument('--describe', action='store_true', help='print checkpoint identity only; not an audit')
    parser.add_argument('--ledger', type=Path)
    parser.add_argument('--store-id', help='external store incarnation, changed on rebuild')
    args = parser.parse_args()
    if not args.describe and (args.ledger is None or not args.store_id):
        parser.error('--ledger and --store-id are required for an audit')
    store = None
    try:
        store = Store(args.database)
        result = store.identity() if args.describe else audit(store, args.ledger, args.store_id)
        print(json.dumps(result, sort_keys=True))
        return 0 if args.describe or result['ok'] else 1
    except (ValueError, OSError, KeyError, TypeError, StopIteration, sqlite3.Error) as exc:
        print(json.dumps({'ok': False, 'fatal': str(exc)}, sort_keys=True))
        return 2
    finally:
        if store:
            store.close_all()


if __name__ == '__main__':
    raise SystemExit(main())
