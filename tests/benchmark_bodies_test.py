#!/usr/bin/env python3
"""Run in Docker with Python and the comparison report's matplotlib."""
import ast
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock

ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / 'benchmark/run.py').read_text()
PREFIX = SOURCE[:SOURCE.index("phase = 'startup'")]


def settings(args):
    namespace = {}
    saved = sys.argv
    try:
        sys.argv = ['run.py', '--manager-pid', '1', *args]
        exec(compile(PREFIX, 'run.py', 'exec'), namespace)
    finally:
        sys.argv = saved
    return namespace


def campaign(name='comparison-bodies.list'):
    rows = []
    for line in (ROOT / 'benchmark' / name).read_text().splitlines():
        if not line.strip() or line.lstrip().startswith('#'): continue
        run, image, config, *args = line.split()
        rows.append((run, settings(['--config', config, *args])))
    return rows


class BodyCampaignTest(unittest.TestCase):
    def test_cohorts_calibration_and_buffer_bounds(self):
        rows = campaign()
        self.assertEqual(len(rows), 40)
        self.assertEqual(len({name for name, _ in rows}), 40)
        calibrations = {ns['a'].body_size: ns['a'] for _, ns in rows if ns['a'].type == 'calibration'}
        for name, ns in rows:
            a = ns['a']
            self.assertEqual(a.read_grow_max, 0)
            self.assertGreater(a.fill_rate*a.body_size/2**20, 99)
            self.assertLessEqual(a.fill_rate*a.body_size/2**20, 128)
            self.assertLessEqual(a.body_size*a.read_workers, 512*2**20)
            self.assertLessEqual(a.body_size*a.verify_workers, 256*2**20)
            self.assertLessEqual(a.body_size*a.fill_workers, 256*2**20)
            self.assertLessEqual(a.body_size*a.hot, 256*2**20)
            if a.body_size > 128000:
                target = int(18.5*2**30)
                self.assertEqual(a.objects, target//a.body_size)
                self.assertLessEqual(a.body_size*a.objects, target)
                self.assertGreater(a.body_size*a.objects, target-a.body_size)
                self.assertEqual(a.probe_keys, a.objects//40)
            if a.type != 'reads': continue
            self.assertEqual(a.mix_rates, '0')
            self.assertEqual(a.hot_rate, float(a.rates.split(',')[0]))
            if a.body_size > 128000:
                self.assertLessEqual(max(float(rate) * a.body_size / 2**20 for rate in a.rates.split(',')), 1000)
            cal = calibrations[a.body_size]
            for key in ('objects', 'hot', 'seed', 'read_workers', 'read_grow_max', 'closed_clients', 'fill_workers', 'verify_workers', 'fill_rate'):
                self.assertEqual(getattr(a, key), getattr(cal, key), (name, key))
            for rate, calibration_rate in zip(a.rates.split(','), cal.rates.split(',')):
                self.assertAlmostEqual(float(rate)*1.25, float(calibration_rate), places=8)

    def test_historical_defaults_and_large_body_headroom(self):
        for _, ns in campaign('comparison.list'):
            self.assertEqual(ns['a'].read_grow_max, 8192)
            self.assertEqual(ns['a'].verify_workers, 64)
        ns = settings(['--config', 'malloc', '--type', 'reads', '--body-size', '52428800'])
        self.assertEqual(ns['a'].initial_slope_ram, 52428800+2000)
        ns = settings(['--config', 'hogan', '--type', 'reads', '--body-size', '52428800'])
        self.assertEqual(ns['a'].initial_slope_disk, 52428800+4096)

    def test_paced_and_verification_forwarding(self):
        ns = settings(['--config', 'malloc', '--type', 'reads', '--read-grow-max', '0', '--verify-workers', '2'])
        definitions = [n for n in ast.parse(SOURCE).body if isinstance(n, ast.FunctionDef) and n.name in ('paced', 'read_hits', 'warm_hot')]
        exec(compile(ast.Module(body=definitions, type_ignores=[]), 'run.py', 'exec'), ns)
        ns.update(capture=Mock(return_value={'time': 0}), ctl=Mock(), drv_async=Mock(),
                  drv_wait=Mock(return_value={}), fetchstats=Mock(return_value={'since_mark': {}, 'forbidden': 0}),
                  wjson=Mock(), forbid=Mock(), drv=Mock(return_value={'covered': 5, 'ids': 5}))
        ns['paced']('uniform-2', 2, 'uniform', 30)
        self.assertEqual(ns['drv_async'].call_args.kwargs['grow_max'], 0)
        ns['warm_hot']('hot-warm')
        self.assertEqual(ns['drv'].call_args.kwargs['workers'], 2)

    def test_completed_reads_use_completion_interval(self):
        source = (ROOT / 'benchmark/analyze.py').read_text()
        node = next(n for n in ast.parse(source).body if isinstance(n, ast.FunctionDef) and n.name == 'window_deltas')
        ns = dict(sample_before=lambda *args: {'time': 1}, sample_after=lambda *args: {'time': 3},
                  between=lambda *args: dict(counter_deltas={}, cache_cpu_seconds=1, cache_cgroup_cpu_seconds=1), OK=1)
        exec(compile(ast.Module(body=[node], type_ignores=[]), 'analyze.py', 'exec'), ns)
        recs = [(0, 0, 2e9, 0, 0, 0, 1), (0, 2e9, 4e9, 0, 0, 0, 1), (0, 2e9, 2.5e9, 0, 0, 1, 1)]
        result = ns['window_deltas']([], 1, 3, (), recs)
        self.assertEqual(result['driver_requests_in_interval'], 2)
        self.assertEqual(result['driver_delivered_in_interval'], 1)

    def test_fill_must_drain_before_probes_or_reads(self):
        ns = settings(['--config', 'malloc', '--type', 'reads'])
        node = next(n for n in ast.parse(SOURCE).body if isinstance(n, ast.FunctionDef) and n.name == 'fill_and_verify')
        exec(compile(ast.Module(body=[node], type_ignores=[]), 'run.py', 'exec'), ns)
        ns.update(headroom=Mock(return_value={'ok': True}), wjson=Mock(), fill=Mock(return_value={}),
                  drain=Mock(return_value={'drained': False, 'busy': ['queue']}), fail=Mock(), ten=Mock())
        self.assertFalse(ns['fill_and_verify'](40))
        ns['fail'].assert_called_once_with('fill', 'not-drained', busy=['queue'])
        ns['ten'].assert_not_called()


class BodyReportTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.runs = self.root / 'runs'
        self.runs.mkdir()
        self.summaries = {}
        for name, ns in campaign():
            a = ns['a']
            phases = {}
            for kind in ('uniform', 'hot'):
                for rate in map(float, a.rates.split(',')):
                    phases[f'{kind}-{int(rate)}'] = dict(kind='paced', set=kind, target='127.0.0.1:29180', rate=rate,
                        valid=True, from_schedule=dict(p50_ms=1, p99_ms=2), measured=dict(offered=int(rate*30)),
                        delivered_per_s=rate, window_deltas=dict(driver_delivered_in_interval=30, cache_cgroup_cpu_seconds=1,
                                                               device_reads=60, device_read_bytes=30*a.body_size))
            phases['closed'] = dict(kind='closed', valid=True, clients=a.closed_clients,
                                    measured=dict(throughput_rps=100 if a.type == 'calibration' else 90))
            self.summaries[name] = dict(run_ok=True, type=a.type, config=a.config, args=vars(a),
                cpu_pinning='honoured', build=dict(image_id='synthetic'), detail=dict(phases=phases,
                fill=dict(rate_per_s=50), fill_memory=dict(memory_current=dict(median=2**30))))

    def tearDown(self):
        self.tmp.cleanup()

    def report(self):
        for name, summary in self.summaries.items():
            path = self.runs / name
            path.mkdir(exist_ok=True)
            (path / 'summary.json').write_text(json.dumps(summary))
        output = self.root / 'report'
        subprocess.run([sys.executable, '-I', str(ROOT / 'benchmark/comparison-report.py'), '--bodies', str(self.runs), str(output)], check=True, capture_output=True)
        self.assertTrue((output / 'body-uniform-latency.png').exists())
        self.assertTrue((output / 'body-hot-latency.svg').exists())
        return (output / 'report.md').read_text()

    def test_fractional_calibration_sparse_p99_and_closed_headroom(self):
        report = self.report()
        self.assertIn('| 52428800 | 378 | Vinyl | uniform | 2 | 2.0 | 100.0 | 60 | 1.000 | 2.000 (sparse)', report)
        self.assertIn('insufficient', report)
        self.assertIn('not maximum fill-speed measurements', report)
        self.assertNotIn('no matching calibration headroom', report)

    def test_body_and_readme_modes_are_exclusive(self):
        result = subprocess.run([sys.executable, '-I', str(ROOT / 'benchmark/comparison-report.py'),
                                 '--bodies', '--readme', str(self.runs), str(self.root / 'report')], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn('not allowed with argument', result.stderr)

    def test_calibration_requires_matching_fill_schedule(self):
        self.summaries['calibration-body-52428800']['args']['fill_rate'] = 1
        report = self.report()
        self.assertIn('| 52428800 | 378 | Hogan | uniform | 2 | 2.0 | 100.0 | 60 | — | — |', report)

    def test_wrong_target_and_invalid_lower_calibration_leave_gaps(self):
        cal = self.summaries['calibration-body-52428800']['detail']['phases']
        cal['uniform-2']['target'] = '127.0.0.1:29181'
        cal['uniform-12']['valid'] = False
        cal['hot-2']['valid'] = False
        cal['hot-2']['invalid_reasons'] = ['worker waited']
        report = self.report()
        self.assertIn('no matching calibration headroom', report)
        self.assertIn('worker waited', report)
        self.assertNotIn('| 52428800 | 400 | Vinyl | uniform | 2 | 2.0 | 100.0 | 60 | 1.000', report)


if __name__ == '__main__':
    unittest.main()
