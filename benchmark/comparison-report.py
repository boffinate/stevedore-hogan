#!/usr/bin/env python3
"""Keep published figures tied to validated run evidence."""
import argparse
import json
import math
from pathlib import Path
import statistics

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter, LogLocator, NullFormatter
from matplotlib.transforms import offset_copy

p = argparse.ArgumentParser()
p.add_argument('--vinyl', choices=('xkey', 'cachetag'), default='xkey')
modes = p.add_mutually_exclusive_group()
modes.add_argument('--bodies', action='store_true', help='report the separate comparison-bodies.list campaign')
modes.add_argument('--readme', action='store_true', help='generate only the Vinyl (malloc) vs Hogan README overview chart')
p.add_argument('runs', type=Path)
p.add_argument('output', type=Path)
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=True)
configs = [('Vinyl', 'malloc-'+a.vinyl), ('Fellow', 'fellow'), ('Hogan', 'hogan')]
colors = dict(Vinyl='#8a3e88', Fellow='#e07a10', Hogan='#2f8cf2')
run_list = 'comparison-bodies.list' if a.bodies else 'comparison.list'
expected = [line.split()[0] for line in Path(__file__).with_name(run_list).read_text().splitlines() if line.strip() and not line.lstrip().startswith('#')]
if a.readme:
    vinyl_tag = 'Vinyl-'+a.vinyl
    expected = [n for n in expected if n == 'calibration' or n in (f'sizing-{vinyl_tag}', 'sizing-Hogan')
                or n.startswith((f'reads-{vinyl_tag}-', 'reads-Hogan-'))]
runs = {}
for path in sorted(a.runs.glob('*/summary.json')):
    if path.parent.name not in expected:
        continue
    s = json.loads(path.read_text())
    s['_path'] = path.parent
    runs[path.parent.name] = s
missing = sorted(set(expected)-runs.keys())
if missing:
    raise SystemExit('Campaign incomplete: '+', '.join(missing))
accepted = [s for s in runs.values() if s['run_ok']]
image_ids = {s['build'].get('image_id') for s in accepted}
if None in image_ids or (not a.readme and len(image_ids) != 1):
    raise SystemExit('Accepted runs must share one recorded image identity')
if any(s['cpu_pinning'] != 'honoured' for s in accepted):
    raise SystemExit('Accepted runs require honoured CPU pinning')
plt.rcParams.update({'font.size': 10, 'axes.spines.top': False, 'axes.spines.right': False,
                     'axes.grid': True, 'grid.alpha': .2, 'legend.frameon': False, 'svg.fonttype': 'none'})


def save(fig, name, tight_layout=True):
    if tight_layout:
        fig.tight_layout()
    for ext in ('png', 'svg'):
        fig.savefig(a.output/f'{name}.{ext}', dpi=160, bbox_inches='tight')
    plt.close(fig)


def log_latency(ax):
    ax.set_yscale('log')
    ax.yaxis.set_major_locator(LogLocator(subs=(1, 2, 5), numticks=12))
    ax.yaxis.set_major_formatter(FuncFormatter(lambda value, position: f'{value:g}'))
    ax.yaxis.set_minor_formatter(NullFormatter())


def run_label(label):
    return 'Vinyl-'+a.vinyl if label == 'Vinyl' else label


def selected(prefix, label):
    return [s for name, s in runs.items() if name.startswith(prefix+run_label(label)) and s['run_ok'] and s['config'] == dict(configs)[label]]


def range_text(xs, digits=3):
    xs = [x for x in xs if x is not None and math.isfinite(x)]
    if not xs: return '—'
    lo, hi = min(xs), max(xs)
    lower, upper = f'{lo:,.{digits}f}', f'{hi:,.{digits}f}'
    return lower if lower == upper else f'{lower}–{upper}'


def matching_calibrations(s):
    defaults = dict(seed=20261211, read_workers=256, read_grow_max=8192, fill_rate=0)
    for cal in runs.values():
        if cal['type'] != 'calibration' or not cal['run_ok']: continue
        if all(cal['args'].get(k, defaults.get(k)) == s['args'].get(k, defaults.get(k))
               for k in ('body_size', 'objects', 'hot', 'seed', 'read_workers', 'read_grow_max', 'fill_rate')):
            yield cal


def phase_value(s, phase, field='p99_ms'):
    d = s['detail']['phases'].get(phase, {})
    if not d.get('valid'): return None
    if phase.startswith(('uniform-', 'hot-')) and phase != 'hot-baseline':
        support = False
        for cal in matching_calibrations(s):
            kind = phase.split('-')[0]
            cps = [v for v in cal['detail']['phases'].values() if v.get('set') == kind and v.get('target') == f"127.0.0.1:{cal['args']['http_port']}" and v.get('kind') == 'paced']
            for cp in cps:
                if cp.get('rate', 0) >= 1.25*d.get('rate', 0) and all(v.get('valid') for v in cps if v.get('rate', 0) <= cp['rate']):
                    support = True
        if not support: return None
    return d.get('from_schedule', {}).get(field)


def body_report():
    cohorts = sorted({(s['args']['body_size'], s['args']['objects']) for name, s in runs.items() if name.startswith('body-')})
    report.extend(['', '## Body-size sensitivity', '', 'One trial per setup and size. Storage budgets and Fellow’s object-size hint remain fixed. Hot sets contain at most 256 MiB of bodies; uniform populations exceed the disk stores’ RAM budgets. Uniform does not mean cold disk: read the measured device traffic. Rates and client counts vary by cohort, so compare systems within a cohort. These are sensitivity checks, not a ranking of small differences. Charts show median latency; p99 below 1,000 samples is labelled sparse (with 60 samples it is the maximum). CPU and device traffic use successful reads completed within the same sampler interval.', '', '| Body bytes | Objects | Setup | Phase | Offered GET/s | Delivered GET/s | Delivered MiB/s | Samples | Calibrated p50 ms | Calibrated p99 ms | Cache CPU ms/MiB | Device reads/MiB | Device MiB/delivered MiB | Status |', '|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|'])
    for kind in ('uniform', 'hot'):
        fig, axes = plt.subplots(math.ceil(len(cohorts)/2), 2, figsize=(11, 3.5*math.ceil(len(cohorts)/2)), squeeze=False)
        for ax, (size, pop) in zip(axes.flat, cohorts):
            for label, config in configs:
                ss = selected(f'body-{size}-', label)
                rates = sorted({float(r) for s in ss for r in s['args']['rates'].split(',')})
                means = []
                for rate in rates:
                    phase = f'{kind}-{int(rate)}'
                    vals = []
                    for s in ss:
                        if rate not in [float(r) for r in s['args']['rates'].split(',')]: continue
                        d = s['detail']['phases'].get(phase, {})
                        value = phase_value(s, phase, 'p50_ms')
                        if value is not None: vals.append(value)
                        w = d.get('window_deltas', {})
                        delivered = d.get('delivered_per_s')
                        cpu = w.get('cache_cgroup_cpu_seconds')
                        n = w.get('driver_delivered_in_interval')
                        ios = w.get('device_reads')
                        io_bytes = w.get('device_read_bytes')
                        samples = d.get('measured', {}).get('offered', 0)
                        p99 = range_text([phase_value(s, phase)])
                        if value is not None and samples < 1000: p99 += ' (sparse)'
                        status = 'calibrated' if value is not None else '; '.join(d.get('invalid_reasons', [])) or 'no matching calibration headroom'
                        delivered_mib = n*size/2**20 if n else None
                        report.append(f'| {size} | {pop} | {label} | {kind} | {rate:g} | {range_text([delivered], 1)} | {range_text([delivered*size/2**20 if delivered is not None else None], 1)} | {samples} | {range_text([value])} | {p99} | {range_text([cpu*1000/delivered_mib if value is not None and cpu is not None and delivered_mib else None])} | {range_text([ios/delivered_mib if value is not None and ios is not None and delivered_mib else None])} | {range_text([io_bytes/(n*size) if value is not None and io_bytes is not None and n else None])} | {status} |')
                    means.append(statistics.mean(vals) if vals else math.nan)
                ax.plot(rates, means, 'o-', label=label, color=colors[label])
            ax.set(xlabel='Offered GET/s', ylabel=f'{kind.capitalize()} p50 (ms)', title=f'{size:,} bytes; {pop:,} objects')
            log_latency(ax)
            ax.legend()
        for ax in list(axes.flat)[len(cohorts):]: ax.set_visible(False)
        save(fig, f'body-{kind}-latency')

    report.extend(['', '## Population preparation, RAM and closed-loop uniform reads', '', 'Fills are paced preparation, not maximum fill-speed measurements. The scheduled start rate is identical across systems within a cohort; delayed workers can catch up in bursts, so it is not a hard bandwidth limit. Delivered fill rates measure responses; asynchronous persistence can finish later. RAM includes charged OS file cache after fill and drain. Closed-loop figures are achieved throughput at the stated clients; insufficient or missing generator headroom prevents a storage-capacity claim.', '', '| Body bytes | Objects | Setup | Fill clients | Fill schedule MiB/s | Fill elapsed s | Delivered fill MiB/s | After-fill RAM GiB | Closed clients | Closed GET/s | Closed MiB/s | Generator headroom |', '|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---|'])
    for size, pop in cohorts:
        for label, config in configs:
            for s in selected(f'body-{size}-', label):
                detail = s['detail']
                fill = detail.get('fill', {}).get('rate_per_s')
                ram = (detail.get('fill_memory') or {}).get('memory_current', {}).get('median')
                cp = detail['phases'].get('closed', {})
                throughput = cp.get('measured', {}).get('throughput_rps') if cp.get('valid') else None
                refs = []
                for cal in matching_calibrations(s):
                    c = cal['detail']['phases'].get('closed', {})
                    ref = c.get('measured', {}).get('throughput_rps')
                    if c.get('valid') and c.get('clients') == cp.get('clients') and ref is not None: refs.append(ref)
                status = 'unavailable' if throughput is None else 'uncalibrated' if not refs else 'at least 25%' if max(refs) >= 1.25*throughput else 'insufficient'
                schedule = s['args'].get('fill_rate', 0)*size/2**20
                elapsed = detail.get('fill', {}).get('seconds')
                report.append(f'| {size} | {pop} | {label} | {s["args"]["fill_workers"]} | {range_text([schedule], 1) if schedule else "unpaced"} | {range_text([elapsed], 1)} | {range_text([fill*size/2**20 if fill is not None else None], 1)} | {range_text([ram/2**30 if ram is not None else None])} | {cp.get("clients", "—")} | {range_text([throughput], 1)} | {range_text([throughput*size/2**20 if throughput is not None else None], 1)} | {status} |')
    (a.output/'report.md').write_text('\n'.join(report)+'\n')


README_THEMES = {
    # Vinyl's brand purple. The darker blue is for Hogan's label text: the line blue is only 3.4:1 on white.
    '': dict(bg='#ffffff', ink='#191919', ink2='#666666', grid='#e6e6e6',
             vinyl=colors['Vinyl'], hogan=colors['Hogan'], hogan_text='#1a6fd6'),
    # Lighter tints of the same hues: #8a3e88 is only 2.8:1 on GitHub's dark background.
    '-dark': dict(bg='#0d1117', ink='#e6edf3', ink2='#9198a1', grid='#2a313a',
                  vinyl='#b46ab2', hogan='#4f9cf7', hogan_text='#4f9cf7'),
}


def readme_chart():
    sizing = {}
    for label in ('Vinyl', 'Hogan'):
        ss = selected('sizing-', label)
        if not ss:
            raise SystemExit(f'README chart needs an accepted sizing run for {label}')
        rows = [r for r in ss[0]['detail']['checkpoints'] if r['verified']]
        sizing[label] = ([r['n']/1e6 for r in rows], [r['memory']['memory_current']['median']/2**30 for r in rows])
    rates = [1000, 5000, 10000, 20000, 30000]
    xs = [r/1000 for r in rates]

    def p99(label, kind):
        ss = selected('reads-', label)
        vals = [[v for s in ss if (v := phase_value(s, f'{kind}-{r}')) is not None] for r in rates]
        return [statistics.mean(v) if v else math.nan for v in vals]
    vinyl, hot, disk = p99('Vinyl', 'uniform'), p99('Hogan', 'hot'), p99('Hogan', 'uniform')

    for suffix, T in README_THEMES.items():
        rc = {'font.family': 'Liberation Sans', 'font.size': 11, 'axes.titlesize': 15, 'axes.titleweight': 'bold',
              'axes.titlelocation': 'left', 'axes.titlepad': 14, 'axes.spines.left': False, 'axes.grid': True,
              'axes.grid.axis': 'y', 'axes.axisbelow': True, 'grid.color': T['grid'], 'grid.alpha': 1,
              'axes.edgecolor': T['ink2'], 'axes.labelcolor': T['ink2'], 'axes.labelpad': 10,
              'xtick.color': T['ink2'], 'ytick.color': T['ink2'], 'ytick.left': False, 'text.color': T['ink'],
              'figure.facecolor': T['bg'], 'axes.facecolor': T['bg'], 'savefig.facecolor': T['bg']}
        with plt.rc_context(rc):
            fig, (ax_ram, ax_lat) = plt.subplots(1, 2, figsize=(9.4, 3.9), gridspec_kw=dict(wspace=0.5))
            lh = 11*1.35

            def lines(ax, xy, rows, dx, dy, ha='left'):
                # rows are (text, colour, bold); dy centres the first row relative to the point.
                for i, (text, color, bold) in enumerate(rows):
                    ax.annotate(text, xy, xytext=(dx, dy - i*lh), textcoords='offset points', ha=ha,
                                va='center', color=color, fontweight='bold' if bold else 'normal',
                                annotation_clip=False)

            def dot(ax, x, y, color):
                ax.plot([x], [y], 'o', ms=7, color=color, mec=T['bg'], mew=2, zorder=6, clip_on=False)

            (vx, vy), (hx, hy) = sizing['Vinyl'], sizing['Hogan']
            for x, y, color in ((vx, vy, T['vinyl']), (hx, hy, T['hogan'])):
                ax_ram.plot(x, y, color=color, lw=2.2, solid_capstyle='round', zorder=4)
                dot(ax_ram, x[-1], y[-1], color)
            lines(ax_ram, (vx[-1], vy[-1]), [('Vinyl', T['ink'], True), (f'{vy[-1]:.1f} GiB', T['ink2'], False)], 10, 0)
            lines(ax_ram, (hx[-1], hy[-1]), [('Vinyl + Hogan', T['ink'], True), (f'{hy[-1]:.1f} GiB', T['ink2'], False)],
                  0, 10 + 1.5*lh, ha='right')
            ax_ram.set_xlim(0, 4.15)
            ax_ram.set_ylim(0, 26)
            ax_ram.set_xticks([0, 1, 2, 3, 4], ['0', '1M', '2M', '3M', '4M'])
            ax_ram.set(xlabel='Cached 15 KB objects', ylabel='Cache RAM (GiB)', title='RAM as the cache grows')

            ax_lat.plot(xs, disk, color=T['hogan'], lw=2.2, solid_capstyle='round', zorder=4)
            ax_lat.plot(xs, vinyl, color=T['vinyl'], lw=2.2, solid_capstyle='round', zorder=4)
            # The two RAM results coincide, so Hogan's are open markers on Vinyl's line, not a second line.
            ax_lat.plot(xs, hot, 'o', ms=8, mfc=T['bg'], mec=T['hogan'], mew=1.8, zorder=5, clip_on=False)
            dot(ax_lat, xs[-1], disk[-1], T['hogan'])
            lines(ax_lat, (xs[-1], disk[-1]), [('Hogan,', T['hogan_text'], True), ('random reads', T['hogan_text'], True)], 12, 0)
            end = (xs[-1], (vinyl[-1] + hot[-1])/2)
            lines(ax_lat, end, [('Vinyl', T['vinyl'], True), ('Hogan,', T['hogan_text'], True),
                                ('repeat reads', T['hogan_text'], True)], 30, lh)
            for dy, style in ((lh, dict(marker='_', ms=12, mew=2.4, color=T['vinyl'])),
                              (0, dict(marker='o', ms=8, mfc=T['bg'], mec=T['hogan'], mew=1.8))):
                ax_lat.plot([end[0]], [end[1]], ls='', clip_on=False, zorder=6,
                            transform=offset_copy(ax_lat.transData, fig=fig, x=19, y=dy, units='points'), **style)
            ax_lat.set_xlim(0, 30.5)
            ax_lat.set_ylim(0, 0.3)
            ax_lat.set_yticks([0, 0.1, 0.2, 0.3])
            ax_lat.set_xticks([0, 10, 20, 30], ['0', '10k', '20k', '30k'])
            ax_lat.set(xlabel='Offered GET/s', ylabel='p99 read latency (ms)', title='Read latency, 1M objects')
            # tight_layout skips a grid with explicit spacing, and warns.
            save(fig, 'readme-overview'+suffix, tight_layout=False)


if a.readme:
    readme_chart()
    raise SystemExit(0)

report = ['# Operator comparison evidence', '', 'Methods and reproduction commands are in benchmark/README.md. These are observed configuration results, not release acceptance.', '', 'This report retains failed runs and invalid phases. Chart gaps mean no valid, calibration-supported measurement; they never mean zero. Paced read sweeps require clean calibration at least 25% above the offered rate with the same body size, population and hot set. Mixed refill phases have no independent concurrent-refill calibration and are descriptive.', '']
report += [f'Vinyl baseline: malloc + {a.vinyl}. Accepted runs share image `{next(iter(image_ids))}` and honoured CPU pinning.', '']
report += ['| Run | Completed checks | Invalid paced phases |', '|---|---|---|']
for name, s in runs.items():
    phases = s.get('detail', {}).get('phases', {})
    invalid = [k+': '+('; '.join(v.get('invalid_reasons', [])) or 'invalid') for k, v in phases.items() if v.get('kind') == 'paced' and not v.get('valid')]
    report.append(f'| {name} | {s["run_ok"]} | {", ".join(invalid) or "none"} |')

if a.bodies:
    body_report()
    raise SystemExit(0)

for chart, key, ylabel in [('chart1-ram', 'ram', 'Cache cgroup RAM (GiB)'), ('chart2-disk', 'disk', 'Used store above empty (GiB)')]:
    if key == 'disk':
        fig, disk_axes = plt.subplots(1, 2, figsize=(10, 4))
        ax = disk_axes[0]
    else:
        fig, ax = plt.subplots(figsize=(7, 4))
    for label, config in configs:
        ss = selected('sizing-', label)
        if not ss: continue
        rows = [r for r in ss[0]['detail']['checkpoints'] if r['verified']]
        if key == 'ram': vals = [r['memory']['memory_current']['median']/2**30 for r in rows]
        elif label == 'Fellow': vals = [r['store_used']['fellow_g_dsk_bytes']/2**30 for r in rows]
        else: vals = [r['store_used']['dir_allocated']/2**30 for r in rows]
        ax.plot([r['n']/1e6 for r in rows], vals, 'o-', label=label, color=colors[label])
        if key == 'disk':
            disk_axes[1].plot([r['n']/1e6 for r in rows], [r['store_total']['allocated']/2**30 for r in rows], 'o-', label=label, color=colors[label])
        report += ['', f'## {label}: {key}', '', '| Objects | GiB |', '|---:|---:|']
        report += [f'| {r["n"]:,} | {v:.4f} |' for r, v in zip(rows, vals)]
    ax.set(xlabel='Verified live objects (millions)', ylabel=ylabel)
    ax.legend()
    if key == 'disk':
        disk_axes[1].set(xlabel='Verified live objects (millions)', ylabel='Filesystem blocks allocated (GiB)')
        disk_axes[1].legend()
    save(fig, chart)

fig, axes = plt.subplots(1, 2, figsize=(10, 4), sharey=True)
report += ['', '## Reads at one million 15 KB objects', '', '| Setup | Phase | Valid/calibrated trials | p99 from schedule (ms), observed range |', '|---|---|---:|---:|']
for ax, kind in zip(axes, ('uniform', 'hot')):
    for label, config in configs:
        ss = selected('reads-', label)
        rates = [1000, 5000, 10000, 20000, 30000]
        vals = [[v for s in ss if (v := phase_value(s, f'{kind}-{r}')) is not None] for r in rates]
        means = [statistics.mean(v) if v else math.nan for v in vals]
        ax.plot([r/1000 for r in rates], means, 'o-', color=colors[label], label=label)
        ax.fill_between([r/1000 for r in rates], [min(v) if v else math.nan for v in vals], [max(v) if v else math.nan for v in vals], color=colors[label], alpha=.15)
        report += [f'| {label} | {kind}-{r} | {len(v)}/{3 if label == "Vinyl" else 2} | {range_text(v)} |' for r, v in zip(rates, vals)]
    ax.set(xlabel='Offered GET/s (thousands)', title=kind.capitalize())
    log_latency(ax)
    ax.legend()
axes[0].set_ylabel('p99 from schedule (ms)')
axes[1].tick_params(labelleft=True)
save(fig, 'chart3-read-latency')

fig, axes = plt.subplots(1, 2, figsize=(10, 4))
report += ['', '## Tag invalidation (Fellow unsupported)', '', '| Setup | Coverage | 95% refill (s) | Untouched p99 during refill (ms) |', '|---|---|---:|---:|']
for label in ('Vinyl', 'Hogan'):
    xs, times, tails = [], [], []
    for cov in ('c05', 'c10', 'c25', 'c50'):
        s = runs.get(f'purge-{cov}-{run_label(label)}')
        if not s or not s['run_ok'] or not s['detail'].get('valid'): continue
        d = s['detail']; xs.append(int(cov[1:])); times.append(d.get('t95_s') or math.nan); tails.append(d.get('until_95_refreshed', {}).get('p99_ms') or math.nan)
        report.append(f'| {label} | {cov} | {range_text([d.get("t95_s")])} | {range_text([d.get("until_95_refreshed", {}).get("p99_ms")])} |')
    for ax, vals in zip(axes, (times, tails)):
        ax.plot(xs, vals, 'o-', label=label, color=colors[label]); ax.legend(); ax.set_xlabel('Objects invalidated (%)')
axes[0].set_ylabel('Time to 95% refill (s)'); axes[1].set_ylabel('Untouched read p99 (ms)')
save(fig, 'chart4-purge-coverage')

fig, axes = plt.subplots(1, 2, figsize=(10, 4))
report += ['', '## Native URL invalidation', '', 'One trial per setup. Each group is ten serial native URL purges followed by ten refills; hot reads run at 5,000 GET/s.', '', '| Setup | Groups/s | Untouched read p99 (ms) |', '|---|---:|---:|']
for ax, rate in zip(axes, (5, 50)):
    for i, (label, config) in enumerate(configs):
        ss = selected('url-', label)
        vals = [v for s in ss if (v := phase_value(s, f'mix-{rate}')) is not None]
        if vals: ax.bar(i, statistics.mean(vals), color=colors[label])
        report.append(f'| {label} | {rate} | {range_text(vals)} |')
    ax.set(xticks=range(3), xticklabels=[c[0] for c in configs], ylabel='Untouched read p99 (ms)', title=f'{rate*10} URL purges/s')
save(fig, 'chart5-url-replacement')

fig, axes = plt.subplots(1, 2, figsize=(10, 4))
report += ['', '## Clean restart', '', '| Setup | Stop (s) | Ready after start (s) | Full retained audit / cold refill (s) |', '|---|---:|---:|---:|']
for i, (label, config) in enumerate(configs):
    ds = []
    for s in selected('lifecycle-', label):
        path = s['_path']/'lifecycle.json'
        if path.exists(): ds.append(json.loads(path.read_text()))
    vals = [[d[k] for d in ds] for k in ('stop_seconds', 'ready_seconds', 'audit_or_refill_seconds')]
    report.append(f'| {label} | '+ ' | '.join(range_text(v) for v in vals)+' |')
    for ax, v in zip(axes, vals[:2]):
        if v:
            mean = statistics.mean(v)
            ax.bar(i, mean, color=colors[label]); ax.errorbar(i, mean, yerr=[[mean-min(v)], [max(v)-mean]], color='black', capsize=3)
for ax, title in zip(axes, ('Clean stop', 'HTTP readiness after start')):
    ax.set(xticks=range(3), xticklabels=[c[0] for c in configs], ylabel='Seconds', title=title)
save(fig, 'chart6-restart')

fig, ax = plt.subplots(figsize=(7, 4))
paced_fill = any(s['args'].get('fill_rate', 0) > 0 for label, _ in configs for s in selected('reads-', label))
report += ['', '## Initial fill', '', 'Response throughput, with inventory counts and seeded read probes checked after the drain; asynchronous disk persistence may complete after the last response. This is not a durable-ingest throughput claim.']
if paced_fill:
    report += ['', 'Paced fills prepare the read populations. Their response throughput is constrained by the scheduled start rate, so these results do not measure maximum fill capacity or rank ingestion speed. Delayed workers may catch up in bursts; the schedule is not a hard bandwidth limit.']
report += ['', '| Setup | Scheduled starts/s | Objects/s (observed range) | Cache CPU ms/object including drain |', '|---|---:|---:|---:|']
for i, (label, config) in enumerate(configs):
    ss = selected('reads-', label)
    schedules = [s['args'].get('fill_rate', 0) for s in ss]
    vals = [s['detail']['fill']['rate_per_s'] for s in ss]
    cpu = [s['detail']['fill'].get('cgroup_cpu_ms_per_object_with_drain') for s in ss]
    schedule = range_text(schedules, 0) if schedules and all(schedules) else 'unpaced' if not any(schedules) else 'mixed paced/unpaced'
    report.append(f'| {label} | {schedule} | {range_text(vals, 0)} | {range_text(cpu)} |')
    if vals:
        mean = statistics.mean(vals)
        ax.bar(i, mean, color=colors[label])
        ax.errorbar(i, mean, yerr=[[mean-min(vals)], [max(vals)-mean]], color='black', capsize=3)
ax.set(xticks=range(3), xticklabels=[c[0] for c in configs], ylabel='Successful fill responses/s', title=('Paced population fill' if paced_fill else 'Cold fill responses')+': one million 15 KB bodies')
if paced_fill:
    fig.text(.5, .01, 'Scheduled population preparation, not maximum fill capacity.', ha='center', fontsize=9)
    fig.tight_layout(rect=(0, .04, 1, 1))
save(fig, 'chart7-fill', tight_layout=not paced_fill)

fig, axes = plt.subplots(1, 2, figsize=(10, 4), sharey=True)
report += ['', '## Body size sensitivity', '', '| Body bytes | Objects | Setup | GET/s | Uniform p99 (ms) |', '|---:|---:|---|---:|---:|']
for ax, size, pop in zip(axes, (1000, 128000), (1000000, 100000)):
    for label, config in configs:
        ss = selected(f'body-{size}-', label)
        rates = [1000, 5000, 10000]
        vals = [[v for s in ss if (v := phase_value(s, f'uniform-{rate}')) is not None] for rate in rates]
        ax.plot([rate/1000 for rate in rates], [statistics.mean(v) if v else math.nan for v in vals], 'o-', label=label, color=colors[label])
        for rate, v in zip(rates, vals):
            report.append(f'| {size} | {pop} | {label} | {rate} | {range_text(v)} |')
    ax.set(xlabel='Offered GET/s (thousands)', title=f'{size:,} bytes; {pop:,} objects')
    log_latency(ax)
    ax.legend()
axes[0].set_ylabel('Uniform p99 (ms)')
axes[1].tick_params(labelleft=True)
save(fig, 'chart8-body-size')

report += ['', '## CPU, delivered rate and disk reads at 30,000 GET/s', '', '| Setup | Keys | Delivered GET/s | CPU n/eligible | Cache CPU ms/request | I/O n/eligible | Device reads/request |', '|---|---|---:|---:|---:|---:|---:|']
for label, config in configs:
    for kind in ('uniform', 'hot'):
        ds = [s['detail']['phases'][f'{kind}-30000'] for s in selected('reads-', label) if phase_value(s, f'{kind}-30000') is not None]
        delivered = [d.get('delivered_per_s') for d in ds]
        cpu = [d.get('window_deltas', {}).get('cache_cgroup_cpu_s_per_1000_driver_requests') for d in ds]
        ios = []
        for d in ds:
            w = d.get('window_deltas', {})
            n = w.get('driver_requests_in_interval')
            if n and w.get('device_reads') is not None: ios.append(w['device_reads']/n)
        n = 3 if label == 'Vinyl' else 2
        report.append(f'| {label} | {kind} | {range_text(delivered, 0)} | {sum(v is not None for v in cpu)}/{n} | {range_text(cpu, 4)} | {len(ios)}/{n} | {range_text(ios, 3)} |')

report += ['', '## RAM tagging baseline selection', '', 'Both use malloc, four tags per object and production builds. Cachetag uses its default direct representation (interning disabled). Entries show observed ranges and measurement counts; single coverage runs do not establish small differences. Mixed-phase CPU covers all driver operations, including purge and refill work.', '', '| Baseline | Phase | Latency n/eligible | Read p99 (ms) | CPU n/eligible | Cache CPU ms/driver operation |', '|---|---|---:|---:|---:|---:|']
for config in ('malloc-xkey', 'malloc-cachetag'):
    ss = [s for name, s in runs.items() if name.startswith('reads-Vinyl-') and s['config'] == config and s['run_ok']]
    for phase in ('uniform-30000', 'hot-30000', 'mix-5', 'mix-50'):
        eligible = [s for s in ss if phase_value(s, phase) is not None]
        vals = [phase_value(s, phase) for s in eligible]
        cpu = [s['detail']['phases'][phase].get('window_deltas', {}).get('cache_cgroup_cpu_s_per_1000_driver_requests') for s in eligible]
        report.append(f'| {config} | {phase} | {len(eligible)}/3 | {range_text(vals)} | {sum(v is not None for v in cpu)}/3 | {range_text(cpu, 4)} |')

report += ['', '## RAM baseline capacity and broad-purge evidence', '', '| Baseline | Verified objects | RAM GiB |', '|---|---:|---:|']
for config in ('malloc-xkey', 'malloc-cachetag'):
    ss = [s for name, s in runs.items() if name.startswith('sizing-') and s['config'] == config and s['run_ok']]
    for s in ss:
        for row in s['detail']['checkpoints']:
            if row['verified']:
                report.append(f'| {config} | {row["n"]:,} | {row["memory"]["memory_current"]["median"]/2**30:.4f} |')
report += ['', '| Baseline | Coverage | Ack ms | 95% refill seconds | Untouched p99 ms |', '|---|---|---:|---:|---:|']
for config in ('malloc-xkey', 'malloc-cachetag'):
    for name, s in runs.items():
        if not name.startswith('purge-') or s['config'] != config or not s['run_ok'] or not s['detail'].get('valid'): continue
        d = s['detail']
        report.append(f'| {config} | {s["args"]["coverage"]} | {range_text([d.get("ack_seconds")*1000], 3)} | {range_text([d.get("t95_s")])} | {range_text([d.get("until_95_refreshed", {}).get("p99_ms")])} |')

report += ['', '## Closed-loop reads after tag replacement', '', '64 concurrent clients; mark insufficient generator headroom when the matching calibration has less than 25% throughput headroom. This does not prove which component limited throughput. Fellow has no preceding tag replacement because tags are unsupported.', '', '| Setup | Measured requests/s | Trials | Insufficient headroom trials |', '|---|---:|---:|---:|']
cal = runs.get('calibration', {})
cp = cal.get('detail', {}).get('phases', {}).get('closed', {})
ref = cp.get('measured', {}).get('throughput_rps') if cal.get('run_ok') and cp.get('valid') else None
fig, ax = plt.subplots(figsize=(8, 4.5))
for label, config in configs:
    ds = [s['detail']['phases'].get('closed', {}) for s in selected('reads-', label)]
    vals = [d['measured']['throughput_rps'] for d in ds if d.get('valid')]
    limited = sum(v*1.25 > ref for v in vals) if ref else None
    report.append(f'| {label} | {range_text(vals, 0)} | {len(vals)} | {limited if limited is not None else "uncalibrated"} |')
    if not vals:
        continue
    mean = statistics.mean(vals)
    bar = ax.bar(label, mean, color=colors[label], alpha=.8,
                 yerr=[[mean-min(vals)], [max(vals)-mean]], capsize=5)
    qualified = limited == 0
    if not qualified:
        bar[0].set_hatch('///')
    note = f'n={len(vals)}' if qualified else f'n={len(vals)}; limited driver headroom' if limited else f'n={len(vals)}; uncalibrated'
    ax.annotate(note, (bar[0].get_x()+bar[0].get_width()/2, max(vals)), xytext=(0, 7), textcoords='offset points', ha='center', fontsize=9)
ax.yaxis.set_major_formatter(FuncFormatter(lambda value, position: f'{value/1000:g}k'))
ax.set(ylabel='Successful reads/s', title='Closed-loop uniform reads with 64 clients')
ax.set_ylim(0, ax.get_ylim()[1]*1.17)
fig.text(.5, .01, 'Observed throughput, not maximum capacity; whiskers show trial ranges.', ha='center', fontsize=9)
fig.tight_layout(rect=(0, .04, 1, 1))
save(fig, 'chart10-read-throughput')
report += ['', 'chart10-read-throughput shows the observed 64-client throughput and trial ranges. Hatched bars lack 25% generator headroom. No concurrency sweep was run, so none of these bars establishes maximum RPS.']
fig, ax = plt.subplots(figsize=(8, 4))
for label in ('Vinyl', 'Hogan'):
    s = runs.get(f'purge-c50-{run_label(label)}')
    if not s or not s['run_ok'] or not s['detail'].get('valid'): continue
    d = s['detail']
    rows = [row for row in d['timeline'] if row.get('p99_ms') is not None]
    ax.plot([row['second'] for row in rows], [row['p99_ms'] for row in rows], color=colors[label], label=label, linewidth=1)
    if d.get('t95_s') is not None:
        ax.axvline(d['t95_s'], color=colors[label], linestyle='--', alpha=.5)
ax.axvline(0, color='gray', linewidth=.7)
ax.set(xlabel='Seconds from tag purge', ylabel='One-second read p99 (ms)', title='Untouched reads throughout a 50% tag purge and refill')
log_latency(ax)
ax.legend()
save(fig, 'chart9-purge-timeline')
report += ['', '## Full broad-purge timelines', '', 'chart9-purge-timeline shows every one-second p99 from the 20-second baseline through the full 180-second after-purge window. Dashed lines mark 95% refill. This retains latency spikes that occur after refill; no recovery SLO is inferred from a single late second. Fellow has no tag-purge workload.']
report += ['', '## RAM in the response-size cohorts', '', 'Each value is the cache cgroup median after fill/drain at that cohort’s stated population. The populations differ, so these rows are configuration sensitivity checks, not a per-byte scaling fit.', '', '| Body bytes | Objects | Setup | RAM GiB |', '|---:|---:|---|---:|']
for size in (1000, 128000):
    for config in ('malloc-xkey', 'malloc-cachetag', 'fellow', 'hogan'):
        for name, s in runs.items():
            if not name.startswith(f'body-{size}-') or s['config'] != config or not s['run_ok']: continue
            ram = s['detail'].get('fill_memory', {}).get('memory_current', {}).get('median')
            report.append(f'| {size} | {s["args"]["objects"]} | {config} | {range_text([ram/2**30 if ram is not None else None])} |')
(a.output/'report.md').write_text('\n'.join(report)+'\n')
readme_chart()
