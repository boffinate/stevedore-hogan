#!/usr/bin/env python3
"""Compare cache memory and reads in the four-million-object tuning trial."""
import argparse
import json
from pathlib import Path
import statistics

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter

p = argparse.ArgumentParser()
p.add_argument('runs', type=Path)
p.add_argument('output', type=Path)
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=True)
arms = [('Fellow', 'fellow', '#d65b16'), ('Hogan 512/512', 'baseline', '#008d71'),
        ('Hogan 320/64', 'lean', '#6840ad'), ('Hogan 320/512', 'rebalance', '#257de0')]
rows = []
for label, prefix, color in arms:
    for trial in (1, 2):
        name = f'{prefix}-{trial}'
        root = a.runs/name
        s = json.loads((root/'summary.json').read_text())
        if not s['run_ok'] or s['cpu_pinning'] != 'honoured':
            raise SystemExit(f'Invalid run: {name}')
        if s['config'] != ('fellow' if prefix == 'fellow' else 'hogan'):
            raise SystemExit(f'Configuration mismatch: {name}')
        if any(s['args'][key] != value for key, value in [('objects', 4000000), ('body_size', 15000), ('hot', 20000)]):
            raise SystemExit(f'Workload mismatch: {name}')
        samples = [json.loads(line) for line in (root/'samples.jsonl').read_text().splitlines()]
        memory = [x['cgroup']['memory_current']/2**30 for x in samples if 'cgroup' in x]
        row = dict(label=label, run=name, image=s['build']['image_id'],
                   after_fill_gib=s['detail']['fill_memory']['memory_current']['median']/2**30,
                   sampled_max_gib=max(memory), phases={})
        for phase in ['uniform-30000', 'hot-30000', 'mix-50', 'closed']:
            d = s['detail']['phases'].get(phase)
            if d is None and prefix == 'fellow' and phase == 'mix-50':
                continue
            if not d or not d['valid']:
                raise SystemExit(f'Invalid phase: {name}/{phase}')
            window = json.loads((root/f'{phase}.summary.json').read_text())['window']
            window_memory = [x['cgroup']['memory_current']/2**30 for x in samples
                             if 'cgroup' in x and window['measure_from'] <= x['time'] < window['end']]
            if len(window_memory) < 25:
                raise SystemExit(f'Insufficient memory samples: {name}/{phase}')
            w = d['window_deltas']
            n = w['driver_requests_in_interval']
            row['phases'][phase] = dict(
                ram_gib=statistics.median(window_memory),
                rps=d.get('delivered_per_s', d['measured'].get('throughput_rps')),
                p99_ms=d.get('from_schedule', {}).get('p99_ms', d['measured'].get('latency', {}).get('p99_ms')),
                cpu_ms_per_operation=w['cache_cgroup_cpu_s_per_1000_driver_requests'],
                device_reads_per_operation=w['device_reads']/n,
                load_cpu_cores=w['load_cgroup_cpu_seconds']/w['seconds'])
        rows.append(row)
if len({r['image'] for r in rows}) != 1:
    raise SystemExit('Runs must share an image')


def span(values, digits=3):
    lo, hi = min(values), max(values)
    return f'{lo:,.{digits}f}' if round(lo, digits) == round(hi, digits) else f'{lo:,.{digits}f}–{hi:,.{digits}f}'


plt.rcParams.update({'font.size': 10, 'axes.spines.top': False, 'axes.spines.right': False,
                     'axes.grid': True, 'grid.alpha': .2, 'svg.fonttype': 'none'})
fig, ax = plt.subplots(figsize=(8, 5))
for label, prefix, color in arms:
    selected = [r for r in rows if r['label'] == label]
    xs = [r['phases']['closed']['ram_gib'] for r in selected]
    ys = [r['phases']['closed']['rps'] for r in selected]
    x, y = statistics.mean(xs), statistics.mean(ys)
    ax.errorbar(x, y, xerr=[[x-min(xs)], [max(xs)-x]], yerr=[[y-min(ys)], [max(ys)-y]],
                fmt='o', capsize=4, color=color, label=label, markersize=7)
ax.set(xlabel='Cache cgroup RAM during reads (GiB)', ylabel='Successful reads/s',
       title='RAM and uniform read throughput at four million objects')
ax.yaxis.set_major_formatter(FuncFormatter(lambda value, position: f'{value/1000:g}k'))
ax.margins(x=.15, y=.2)
ax.legend(loc='best', frameon=False)
fig.text(.5, .02, '64 clients; two trials per setup. Whiskers show observed ranges.\nHogan labels give body/block-cache limits in MiB. RAM is the measured-window median.',
         ha='center', fontsize=9)
fig.tight_layout(rect=(0, .09, 1, 1))
for ext in ('png', 'svg'):
    fig.savefig(a.output/f'chart11-memory-throughput.{ext}', dpi=160, bbox_inches='tight')
plt.close(fig)

report = ['# RAM and read-throughput tradeoffs', '',
          'Four million 15,000-byte objects, 20,000 hot keys, two trials per setup. All arms retain their measured tags configuration: Fellow has no tag module; Hogan retains native tags and its reaper. Ranges are observed min/max, not confidence intervals. The closed-loop phase follows tag mixes for Hogan; Fellow has no tag mix. Throughput is achieved at 64 clients, not a concurrency-sweep maximum.', '',
          '| Setup | Trials | After-fill RAM GiB | RAM during unpaced reads GiB | Sampled maximum GiB | Unpaced reads/s |',
          '|---|---:|---:|---:|---:|---:|']
for label, prefix, color in arms:
    rs = [r for r in rows if r['label'] == label]
    report.append(f"| {label} | {len(rs)}/2 | {span([r['after_fill_gib'] for r in rs])} | {span([r['phases']['closed']['ram_gib'] for r in rs])} | {span([r['sampled_max_gib'] for r in rs])} | {span([r['phases']['closed']['rps'] for r in rs], 0)} |")
report += ['', '| Setup | Phase | Trials | Read p99 ms | Cache CPU ms/operation | Device reads/operation | Load CPU cores |',
           '|---|---|---:|---:|---:|---:|---:|']
for label, prefix, color in arms:
    rs = [r for r in rows if r['label'] == label]
    for phase in ['uniform-30000', 'hot-30000', 'mix-50', 'closed']:
        ds = [r['phases'][phase] for r in rs if phase in r['phases']]
        if not ds:
            report.append(f'| {label} | {phase} | unsupported | — | — | — | — |')
            continue
        report.append(f"| {label} | {phase} | {len(ds)}/2 | {span([d['p99_ms'] for d in ds])} | {span([d['cpu_ms_per_operation'] for d in ds], 4)} | {span([d['device_reads_per_operation'] for d in ds])} | {span([d['load_cpu_cores'] for d in ds])} |")
(a.output/'report.md').write_text('\n'.join(report)+'\n')
(a.output/'metrics.json').write_text(json.dumps(rows, indent=2)+'\n')
