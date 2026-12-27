#!/usr/bin/env python3
# analyze.py <run dir>                   -> <run>/summary.json and <run>/table.txt
# analyze.py --pairs <run1> <run2>       -> repeatability of two runs of one configuration
# analyze.py --compare <run>...          -> the tables of several runs
# analyze.py --claims <calibration> <run>...
#                                        -> highest claimable rate per sweep and the
#                                           driver-limit flag for each closed loop
# analyze.py --builds <runs of build A>... -- <runs of build B>...
#                                        -> per metric: each run's value, the mean per
#                                           build, B's difference from A in percent and
#                                           the spread among each build's own runs
#
# Latencies come from the raw per-request records (raw/<step>.bin, 40-byte
# little-endian records). "From schedule" is completion minus the slot's
# scheduled time and counts a missed slot as the driver's miss threshold;
# "from send" is completion minus send. "First byte" is the arrival of the
# status line minus send, for the same requests as "from send"; the records do
# not hold it, so it comes from the driver's summary. Window deltas (CPU, I/O,
# counters) come from the one-second samples just outside each measured window.
import json, math, pathlib, re, statistics, struct, sys

REC = struct.Struct('<qqqihBBHHI')
# Fields by index: 0 sched, 1 sent, 2 done, 3 id, 4 status, 5 kind, 6 flags, 7 retries, 8 flags2, 9 obs.
OK, STALE, LATE, MISSED, MEASURED = 1, 2, 4, 8, 16
GROWN = 1  # flags2: sent by a read worker added while all others were busy
LATE_SHARE_MAX = 0.01
CLAIM_HEADROOM = 1.25

def load(p):
    try: return json.loads(pathlib.Path(p).read_text())
    except Exception: return None

def records(R, label):
    p = R/'raw'/f'{label}.bin'
    if not p.exists(): return []
    return list(REC.iter_unpack(p.read_bytes()))

def miss_ns(R, label):
    cmd = load(R/f'{label}.command.json') or []
    if '-miss-ms' in cmd: return int(float(cmd[cmd.index('-miss-ms')+1])*1e6)
    return 1_000_000_000

def cmd_value(R, label, flag):
    cmd = load(R/f'{label}.command.json') or []
    return cmd[cmd.index(flag)+1] if flag in cmd else None

def quantile(v, q):
    return v[max(0, math.ceil(q*len(v))-1)]

def pct(v):
    if not v: return dict(n=0)
    v = sorted(v)
    out = dict(n=len(v))
    for name, q in (('p50', .5), ('p90', .9), ('p95', .95), ('p99', .99), ('p999', .999)):
        out[name+'_ms'] = round(quantile(v, q)/1e6, 4)
    out['max_ms'] = round(v[-1]/1e6, 4)
    return out

def p99(v):
    return quantile(sorted(v), .99)/1e6 if v else None

def sched_lat(r, miss):
    """Latency from schedule; a missed slot counts as the miss threshold, a
    failed request as nothing (it makes the phase invalid instead)."""
    if r[6] & MISSED: return miss
    if r[6] & OK: return r[2]-r[0]
    return None

def cpu(pre, post, key):
    if not pre or not post or not pre.get(key) or not post.get(key): return None
    if pre[key]['pid'] != post[key]['pid'] or pre[key]['start_ticks'] != post[key]['start_ticks']: return 'process changed'
    return round(post[key]['user_s']+post[key]['sys_s']-pre[key]['user_s']-pre[key]['sys_s'], 3)

def store_ids(R):
    """The store's partition (diskstats) and its whole disk (io.stat)."""
    args = (load(R/'settings.json') or {}).get('args', {})
    dev, majmin = args.get('store_dev'), args.get('store_disk_majmin')
    if not dev and (R/'run.txt').exists():
        m = re.search(r'store_fs=/dev/(\S+)', (R/'run.txt').read_text())
        dev = m.group(1) if m else None
    return dev, majmin

# Legacy walker and RAM-history keys stay listed so analyze.py can still compare
# new runs against archived pre-disk-generations baselines; absent keys are omitted.
COUNTERS = ('MAIN.client_req', 'MAIN.cache_hit', 'MAIN.cache_miss', 'MAIN.backend_req', 'MAIN.n_expired', 'MAIN.n_lru_nuked',
            'MAIN.sess_herd', 'MAIN.sess_conn', 'MAIN.sess_dropped', 'MAIN.sess_queued', 'MAIN.fetch_failed',
            'HOGAN.hogan.c_reload', 'HOGAN.hogan.c_reload_bytes', 'HOGAN.hogan.c_persist', 'HOGAN.hogan.c_persist_bytes',
            'HOGAN.hogan.c_tag_stale', 'HOGAN.hogan.c_tag_stale_resident', 'HOGAN.hogan.c_tag_stale_read',
            'HOGAN.hogan.c_tag_stale_read_stub', 'HOGAN.hogan.c_tag_stale_read_resident',
            'HOGAN.hogan.c_tag_stale_block_read', 'HOGAN.hogan.c_tag_stale_read_io', 'HOGAN.hogan.c_stub_slim',
            'HOGAN.hogan.c_tag_purge_complete',
            'HOGAN.hogan.c_tag_digests_checked', 'HOGAN.hogan.c_tag_filter_skip', 'HOGAN.hogan.c_tag_gen_lookup',
            'HOGAN.hogan.c_tag_gen_match', 'HOGAN.hogan.c_tag_gen_read_fail',
            'HOGAN.hogan.c_cap_nuke_objects', 'HOGAN.hogan.c_cap_nuke_disk', 'HOGAN.hogan.c_cap_over',
            'HOGAN.hogan.c_restored', 'HOGAN.hogan.c_restore_skip',
            'HOGAN.hogan.c_walk_pass', 'HOGAN.hogan.c_walk_killed', 'HOGAN.hogan.c_walk_retired', 'HOGAN.hogan.c_walk_scanned', 'HOGAN.hogan.c_delete',
            'HOGAN.hogan.c_reaper_pass', 'HOGAN.hogan.c_reaper_killed', 'HOGAN.hogan.c_reaper_overflow',
            'FELLOW.fellow.c_dsk_obj_get', 'FELLOW.fellow.c_dsk_obj_get_present', 'FELLOW.fellow.c_allocobj', 'FELLOW.fellow.c_mem_obj_free')

GAUGES = ('MAIN.n_object', 'MAIN.n_objectcore', 'MAIN.threads', 'XKEY.g_keys', 'XKEY.g_bytes',
          'FELLOW.fellow.g_dsk_bytes', 'FELLOW.fellow.g_dsk_space', 'FELLOW.fellow.g_mem_bytes', 'FELLOW.fellow.g_mem_space', 'FELLOW.fellow.g_mem_obj',
          'FELLOW.fellow.g_dsk_objsize', 'FELLOW.fellow.g_dsk_objsize_hint',
          'HOGAN.hogan.g_objects', 'HOGAN.hogan.g_resident', 'HOGAN.hogan.g_ondisk', 'HOGAN.hogan.g_stub', 'HOGAN.hogan.g_bytes',
          'HOGAN.hogan.g_live_bytes', 'HOGAN.hogan.g_disk_bytes', 'HOGAN.hogan.g_queue_items', 'HOGAN.hogan.g_nuked_pending',
          'HOGAN.hogan.g_rocksdb_cache_bytes', 'HOGAN.hogan.g_rocksdb_memtable_bytes', 'HOGAN.hogan.g_rocksdb_table_reader_bytes',
          'HOGAN.hogan.g_rocksdb_flushes', 'HOGAN.hogan.g_rocksdb_compactions', 'HOGAN.hogan.g_rocksdb_pending_bytes',
          'HOGAN.hogan.g_tag_history_entries', 'HOGAN.hogan.g_tag_filter_bytes', 'HOGAN.hogan.g_tag_history_bytes',
          'HOGAN.hogan.g_tag_registry_bytes', 'HOGAN.hogan.g_walk_running', 'SMA.malloc.g_bytes', 'SMA.Transient.g_bytes')

def between(pre, post, ids):
    """CPU, I/O and engine deltas between two captures or samples. I/O is
    read for the store's device only: its partition in /proc/diskstats and
    its whole disk in the cgroup's io.stat."""
    if not pre or not post: return None
    dev, majmin = ids
    secs = post['time']-pre['time']
    d = dict(seconds=round(secs, 3), cache_cpu_seconds=cpu(pre, post, 'cache'), manager_cpu_seconds=cpu(pre, post, 'manager'),
             origin_cpu_seconds=cpu(pre, post, 'origin'),
             cache_cgroup_cpu_seconds=(post['cgroup']['cpu_stat']['usage_usec']-pre['cgroup']['cpu_stat']['usage_usec'])/1e6,
             load_cgroup_cpu_seconds=(post['load_cgroup_cpu']['usage_usec']-pre['load_cgroup_cpu']['usage_usec'])/1e6)
    if majmin:
        a, b = pre['cgroup']['io_stat'].get(majmin, {}), post['cgroup']['io_stat'].get(majmin, {})
        d.update(cgroup_io_device=majmin, cgroup_written_bytes=b.get('wbytes', 0)-a.get('wbytes', 0),
                 cgroup_read_bytes=b.get('rbytes', 0)-a.get('rbytes', 0))
    if dev and dev in post['diskstats'] and dev in pre['diskstats']:
        a, b = pre['diskstats'][dev], post['diskstats'][dev]
        d.update(device=dev, device_written_bytes=(b['written_sectors']-a['written_sectors'])*512, device_read_bytes=(b['read_sectors']-a['read_sectors'])*512,
                 device_reads=b['reads']-a['reads'], device_writes=b['writes']-a['writes'])
        if secs > 0:
            d.update(device_writes_per_s=round(d['device_writes']/secs, 1), device_reads_per_s=round(d['device_reads']/secs, 1),
                     device_written_mb_per_s=round(d['device_written_bytes']/secs/1e6, 2))
    v0, v1 = pre.get('vsc') or {}, post.get('vsc') or {}
    d['counter_deltas'] = {k: v1[k]-v0[k] for k in COUNTERS if k in v0 and k in v1}
    d['end_gauges'] = {k: v1.get(k) for k in GAUGES if k in v1}
    d['end_memory'] = dict(memory_current=post['cgroup']['memory_current'], without_file=post['cgroup']['without_file'],
                           rss=post['cache']['rss_bytes'])
    return d

def samples(R):
    out = []
    p = R/'samples.jsonl'
    if not p.exists(): return out
    for line in p.open():
        try: out.append(json.loads(line))
        except ValueError: pass
    return out

def sample_before(S, t):
    return max((d for d in S if d['time'] <= t and d.get('vsc')), key=lambda d: d['time'], default=None)

def sample_after(S, t):
    return min((d for d in S if d['time'] >= t and d.get('vsc')), key=lambda d: d['time'], default=None)

def window_deltas(S, t0, t1, ids, recs=None):
    """Deltas from the last sample at or before t0 to the first at or after
    t1, with cache CPU per 1000 requests over that same interval. Vinyl's
    workers add their request counts to MAIN.client_req in batches, so at
    low rates its delta over a 30 s interval can be off by thousands; with
    the driver's records, CPU is also divided by the requests the driver
    sent inside the same interval."""
    pre, post = sample_before(S, t0), sample_after(S, t1)
    if not pre or not post or post['time']-pre['time'] > (t1-t0)+3:
        raise SystemExit(f'one-second samples missing around the window {t0:.1f}..{t1:.1f}; '
                         f'found {pre and pre["time"]} and {post and post["time"]}')
    b = between(pre, post, ids)
    if b:
        req = b['counter_deltas'].get('MAIN.client_req')
        cc = b['cache_cpu_seconds']
        if isinstance(cc, float) and req:
            b['cache_cpu_s_per_1000_requests'] = round(cc*1000/req, 4)
            b['sess_herd_per_request'] = round(b['counter_deltas'].get('MAIN.sess_herd', 0)/req, 4)
        # The cache container's cgroup: cache-main, the manager and anything
        # else in it, from cpu.stat usage_usec.
        if req:
            b['cache_cgroup_cpu_s_per_1000_requests'] = round(b['cache_cgroup_cpu_seconds']*1000/req, 4)
        if recs is not None:
            lo, hi = pre['time']*1e9, post['time']*1e9
            n = sum(1 for r in recs if lo <= r[1] < hi)
            b['driver_requests_in_interval'] = n
            b['driver_delivered_in_interval'] = sum(1 for r in recs if r[5] == 0 and r[6] & OK and lo <= r[2] < hi)
            if n:
                b['cache_cgroup_cpu_s_per_1000_driver_requests'] = round(b['cache_cgroup_cpu_seconds']*1000/n, 4)
    return b

def sampler_completeness(R, S):
    t = [d['time'] for d in S]
    gaps = [b-a for a, b in zip(t, t[1:])]
    res = load(R/'result.json') or {}
    return dict(samples=len(t), seconds=round(t[-1]-t[0], 1) if t else 0, max_gap_s=round(max(gaps), 3) if gaps else None,
                gaps_over_2s=sum(1 for g in gaps if g > 2), sampler_errors=res.get('sampler_error_count'))

# ---------------------------------------------------------------- paced phases

def validity(m, driver):
    """A phase is valid when every measured slot was sent and answered with
    a fresh, correct body, no slot waited for a worker, at most 1% of slots
    were sent more than the late threshold after their time, and the driver
    exited cleanly. Invalid phases support no performance claim."""
    reasons = []
    if not m['offered']: reasons.append('no measured slots')
    if m['missed']: reasons.append(f"{m['missed']} missed slots")
    if m['failed']: reasons.append(f"{m['failed']} failed requests")
    if m['stale']: reasons.append(f"{m['stale']} stale bodies")
    if driver.get('slots_waited_for_worker'): reasons.append(f"{driver['slots_waited_for_worker']} slots waited for a worker")
    if m['offered'] and m['late'] > LATE_SHARE_MAX*m['offered']: reasons.append(f"{m['late']} late slots (over {LATE_SHARE_MAX:.0%})")
    if driver.get('exit') not in (0, None): reasons.append(f"driver exit {driver.get('exit')}")
    return not reasons, reasons

def paced_phase(R, label, ids, S):
    s = load(R/f'{label}.summary.json') or {}
    w = s.get('window') or {}
    recs = records(R, label)
    miss = miss_ns(R, label)
    reads = [r for r in recs if r[5] == 0 and r[6] & MEASURED]
    ok = [r for r in reads if r[6] & OK]
    driver = {k: s.get(k) for k in ('exit', 'ok', 'errors', 'stale', 'missed', 'late', 'xkey_leaks', 'purge_failures', 'purge_retries',
                                    'reconnects', 'driver_cpu_seconds', 'stream_sha256', 'mix_groups', 'read_workers_added',
                                    'read_workers_at_end', 'slots_waited_for_worker')}
    m = dict(offered=len(reads), ok=len(ok), missed=sum(1 for r in reads if r[6] & MISSED),
             late=sum(1 for r in reads if r[6] & LATE), failed=sum(1 for r in reads if not r[6] & (OK | MISSED)),
             stale=sum(1 for r in reads if r[6] & STALE), by_added_workers=sum(1 for r in reads if r[8] & GROWN))
    valid, why = validity(m, driver)
    rate = cmd_value(R, label, '-rate')
    out = dict(kind='paced', set=cmd_value(R, label, '-set'), rate=float(rate) if rate else None,
               target=cmd_value(R, label, '-cache'), valid=valid, invalid_reasons=why, driver=driver, measured=m,
               from_schedule=pct([x for x in (sched_lat(r, miss) for r in reads) if x is not None]),
               from_send=pct([r[2]-r[1] for r in ok]), first_byte=(s.get('measured') or {}).get('first_byte'),
               first_body=(s.get('measured') or {}).get('first_body'),
               send_delay=pct([r[1]-r[0] for r in ok]),
               origin=s.get('origin_since_mark'))
    if w.get('measure_from') and w.get('end'):
        mf, en = w['measure_from']*1e9, w['end']*1e9
        secs = w['end']-w['measure_from']
        out['offered_per_s'] = round(len(reads)/secs, 1)
        # Delivered: correct reads completed inside the window, whenever they
        # were scheduled, so a growing backlog shows as delivered < offered.
        out['delivered_per_s'] = round(sum(1 for r in recs if r[5] == 0 and r[6] & OK and mf <= r[2] < en)/secs, 1)
        out['window_deltas'] = window_deltas(S, w['measure_from'], w['end'], ids, recs)
        # Group purges and their refills scheduled in the measured window only.
        inwin = lambda r: mf <= r[0] < en
    else:
        mf = None
        inwin = lambda r: True
    def purge_event(r):
        return dict(
            id=r[3],
            sched_s=round(r[0]/1e9, 6),
            sent_s=round(r[1]/1e9, 6),
            done_s=round(r[2]/1e9, 6),
            rel_s=round((r[1]-mf)/1e9, 6) if mf is not None else None,
            ack_ms=round((r[2]-r[1])/1e6, 4) if r[6] & OK else None,
            from_schedule_ms=round((r[2]-r[0])/1e6, 4) if r[6] & OK else None,
            status=r[4],
            ok=bool(r[6] & OK),
            late=bool(r[6] & LATE),
            missed=bool(r[6] & MISSED),
            in_window=bool(inwin(r)),
            retries=r[7],
        )
    gp_all = [r for r in recs if r[5] == 1]
    gp = [r for r in gp_all if inwin(r)]
    if gp or gp_all:
        out['group_purges'] = dict(n=len(gp), ok=sum(1 for r in gp if r[6] & OK), ack=pct([r[2]-r[1] for r in gp if r[6] & OK]),
                                   from_schedule=pct([r[2]-r[0] for r in gp if r[6] & OK]), retries=sum(r[7] for r in gp),
                                   events=[purge_event(r) for r in gp_all])
        rf = [r for r in recs if r[5] == 2 and inwin(r)]
        out['refills'] = dict(n=len(rf), ok=sum(1 for r in rf if r[6] & OK), latency=pct([r[2]-r[1] for r in rf if r[6] & OK]))
    pe = [r for r in recs if r[5] == 3]
    if pe:
        out['purge_events'] = [purge_event(r) for r in pe]
    out['timeline'] = timeline(recs, w.get('measure_from'), w.get('end'), miss)
    return out

def closed_phase(R, label, ids, S):
    s = load(R/f'{label}.summary.json') or {}
    w = s.get('window') or {}
    m = s.get('measured') or {}
    out = dict(kind='closed', target=cmd_value(R, label, '-cache'), clients=int(cmd_value(R, label, '-workers') or 0),
               valid=bool(m.get('valid', not m.get('failed'))) and s.get('exit') == 0 and not s.get('stale'),
               measured=m, driver_cpu_seconds=s.get('driver_cpu_seconds'), errors=s.get('errors'), stale=s.get('stale'),
               origin=s.get('origin_since_mark'))
    if w.get('measure_from') and w.get('end'):
        recs = records(R, label)
        out['window_deltas'] = window_deltas(S, w['measure_from'], w['end'], ids, recs)
        out['timeline'] = timeline(recs, w['measure_from'], w['end'], miss_ns(R, label))
    return out

def timeline(recs, t0, t1, miss, origin_ns=None):
    """One-second buckets by scheduled time of reads: offered, ok (fresh and
    correct), failed, missed, and p99 from schedule (ms) with missed slots at
    the miss threshold."""
    if not t0 or not t1: return []
    base = origin_ns if origin_ns is not None else int(t0*1e9)
    b = {}
    for r in recs:
        if r[5] not in (0, 4): continue
        if not (t0*1e9 <= r[0] < t1*1e9): continue
        k = (r[0]-base)//1_000_000_000
        e = b.setdefault(k, [0, 0, 0, 0, []])
        e[0] += 1
        if r[6] & MISSED:
            e[2] += 1; e[4].append(miss)
        elif r[6] & OK:
            e[3] += 1; e[4].append(r[2]-r[0])
        else:
            e[1] += 1
    return [dict(second=int(k), offered=e[0], failed=e[1], missed=e[2], ok=e[3], p99_ms=p99(e[4]),
                 fresh_pct=round(100*e[3]/e[0], 3) if e[0] else None) for k, e in sorted(b.items())]

def sweeps(phases, origin_port):
    """Per sweep (uniform, hot, or refilled, through the cache): each rate's
    validity and p99, and the highest rate at which this and every lower rate
    was valid."""
    out = {}
    for label, p in phases.items():
        m = re.match(r'(uniform|hot|refilled)-\d+$', label)
        if p.get('kind') != 'paced' or not m or p.get('rate') is None: continue
        if (p.get('target') or '').endswith(f':{origin_port}'): continue
        out.setdefault(m.group(1), []).append(dict(rate=p['rate'], valid=p['valid'], p99_ms=p['from_schedule'].get('p99_ms'),
                                                   invalid_reasons=p['invalid_reasons']))
    res = {}
    for k, rows in out.items():
        rows.sort(key=lambda x: x['rate'])
        hc = None
        for r in rows:
            if not r['valid']: break
            hc = r['rate']
        res[k] = dict(rates=rows, highest_clean_rate=hc)
    return res

# ---------------------------------------------------------------- sizing

def checkpoints(R, ids, S, body_size):
    rows = []
    names = sorted({int(m.group(1)) for p in R.glob('cp-*.ten.json') if (m := re.match(r'cp-(\d+)\.ten\.json', p.name))})
    prev = None
    for n in names:
        tn = load(R/f'cp-{n}.ten.json')
        sm, caps = tn['summary'], tn['captures']
        last = caps[-1]; v = last.get('vsc') or {}
        inv = load(R/f'cp-{n}.inventory.json') or {}
        cp = load(R/f'cp-{n}.checkpoint.json') or {}
        # A guard-stopped checkpoint is named after where the fill stopped,
        # its fill after the target; checkpoint.json links the two.
        fl = cp.get('fill_label') or f'cp-{n}-fill'
        fill = load(R/f'{fl}.summary.json') or {}
        row = dict(n=n, memory=sm, fill_label=fl if fill else None, peak_during_fill=fill.get('peak'), fill_rate_per_s=fill.get('rate_per_s'),
                   fill_seconds=fill.get('elapsed_seconds'), fill_issued=fill.get('issued'), fill_errors=fill.get('errors'),
                   fill_guard_stopped=fill.get('guard_stopped'), fill_latency=fill.get('latency'),
                   inventory_ok=inv.get('ok') if n else None, inventory_bad=inv.get('bad'), probe_ok=cp.get('probe_ok'), probe=cp.get('probe'),
                   drain=cp.get('drain'), store_kinds=last['dir']['kinds'], store_total=last['dir']['total'],
                   gauges={k: v.get(k) for k in GAUGES if k in v}, headroom=load(R/f'cp-{n}.headroom.json'))
        row['verified'] = bool(n == 0 or (row['inventory_ok'] and row['probe_ok']))
        if fill and prev is not None:
            pre = load(R/f'cp-{prev["n"]}.ten.json')['captures'][-1]
            row['since_previous'] = between(pre, last, ids)
            dn = n-prev['n']
            if dn > 0:
                row['incremental_per_object'] = {k: round((sm[k]['median']-prev['memory'][k]['median'])/dn, 1)
                                                 for k in ('memory_current', 'without_file', 'rss', 'pss', 'dir_allocated')}
        rows.append(row)
        prev = row
    empty = rows[0] if rows and rows[0]['n'] == 0 else None
    for r in rows:
        g, e = r['gauges'], (empty or {}).get('gauges', {})
        r['store_used'] = dict(
            fellow_g_dsk_bytes=(g['FELLOW.fellow.g_dsk_bytes']-e.get('FELLOW.fellow.g_dsk_bytes', 0)) if 'FELLOW.fellow.g_dsk_bytes' in g else None,
            dir_allocated=r['store_total']['allocated']-(empty['store_total']['allocated'] if empty else 0),
            hogan_live_bytes=g.get('HOGAN.hogan.g_live_bytes'))
        r['raw_bodies_gib'] = body_size*r['n']/2**30
    return rows

def ols(xs, ys):
    mx, my = statistics.mean(xs), statistics.mean(ys)
    slope = sum((x-mx)*(y-my) for x, y in zip(xs, ys))/sum((x-mx)**2 for x in xs)
    return slope, my-slope*mx

def malloc_fit(rows, body_size):
    """Fit RAM against count with an intercept on 250k, 500k
    and 750k and test the predictions at 1M and later checkpoints; then refit
    over every verified point from 250k to the last verified point."""
    pts = {r['n']: r['memory']['memory_current']['median'] for r in rows if r.get('verified') and r['n']}
    fit_n = [n for n in (250000, 500000, 750000) if n in pts]
    if len(fit_n) < 3: return dict(withheld='fewer than three fit points')
    slope, icpt = ols(fit_n, [pts[n] for n in fit_n])
    tests = {n: dict(measured=pts[n], predicted=icpt+slope*n, error_pct=100*(icpt+slope*n-pts[n])/pts[n]) for n in sorted(pts) if n >= 1000000}
    later = sorted(n for n in pts if n >= 250000)
    slopes = [(pts[b]-pts[a])/(b-a) for a, b in zip(later, later[1:])]
    out = dict(fit_points=fit_n, slope_bytes_per_object=slope, intercept=icpt, tests=tests,
               interval_slopes=dict(zip([f'{a}-{b}' for a, b in zip(later, later[1:])], slopes)), qualifying_points=len(fit_n)+len(tests))
    reasons = []
    if any(abs(t['error_pct']) > 5 for t in tests.values()): reasons.append('a prediction error exceeds 5%')
    if out['qualifying_points'] < 4: reasons.append('fewer than four points qualify')
    if slopes and (max(slopes) > 1.1*min(slopes)): reasons.append('interval slopes differ by more than 10%')
    if reasons:
        out['withheld'] = reasons
    s2, i2 = ols(later, [pts[n] for n in later])
    out['refit'] = dict(points=later, slope_bytes_per_object=s2, intercept=i2, estimate_4m=i2+s2*4000000)
    out['body_floor_4m'] = body_size*4000000
    return out

def sizing(R, ids, S):
    args = (load(R/'settings.json') or {}).get('args', {})
    body_size = args.get('body_size') or 15000
    rows = checkpoints(R, ids, S, body_size)
    end = load(R/'sizing-end.json')
    audit = load(R/'audit.summary.json') or {}
    aw = load(R/'audit-window.json')
    post = load(R/'post-audit.ten.json')
    out = dict(checkpoints=rows, end=end,
               audit=dict(keys=(aw or {}).get('keys'), ids=audit.get('ids'), covered=audit.get('covered'), errors=audit.get('errors'),
                          stale=audit.get('stale'), origin_fetches_refused=audit.get('origin_fetches_refused'), seconds=audit.get('elapsed_seconds'),
                          bitmap_sha256=audit.get('bitmap_sha256'), latency=audit.get('latency')),
               ram_after_audit=post['summary'] if post else None)
    if aw:
        pre, post = load(R/'audit-pre.json'), load(R/'audit-post.json')
        if not pre or not post:
            raise SystemExit('audit-pre.json or audit-post.json missing')
        out['audit']['window'] = between(pre, post, ids)
    if args.get('config') in ('malloc-xkey', 'malloc-cachetag', 'malloc'):
        out['malloc_fit'] = malloc_fit(rows, body_size)
    return out

# ---------------------------------------------------------------- reads, purge

def fill_cpu(R, ids, S):
    """Cache cgroup CPU per filled object: over the fill itself, and over
    the fill and the drain after it (the writer and RocksDB flushes go on
    after the last response)."""
    fill = load(R/'fill.summary.json') or {}
    dr = load(R/'fill-drain.drain.json') or {}
    t0, wall, n = fill.get('started'), fill.get('wall_seconds'), fill.get('issued')
    if not t0 or not wall or not n: return {}
    out = {}
    pre, post = sample_before(S, t0), sample_after(S, t0+wall)
    if pre and post and post['time']-pre['time'] <= wall+3:
        out['cgroup_cpu_ms_per_object'] = round((post['cgroup']['cpu_stat']['usage_usec']-pre['cgroup']['cpu_stat']['usage_usec'])/1e3/n, 4)
        c = cpu(pre, post, 'cache')
        if isinstance(c, float): out['cache_main_cpu_ms_per_object'] = round(c*1000/n, 4)
    if dr.get('seconds') is not None:
        post2 = sample_after(S, t0+wall+dr['seconds'])
        if pre and post2:
            out['cgroup_cpu_ms_per_object_with_drain'] = round((post2['cgroup']['cpu_stat']['usage_usec']-pre['cgroup']['cpu_stat']['usage_usec'])/1e3/n, 4)
    return out

def reads(R, ids, S):
    phases = {}
    for p in sorted(R.glob('*.summary.json')):
        label = p.name[:-len('.summary.json')]
        s = load(p) or {}
        if s.get('action') == 'paced':
            phases[label] = paced_phase(R, label, ids, S)
        elif s.get('action') == 'closed':
            phases[label] = closed_phase(R, label, ids, S)
    fill = load(R/'fill.summary.json') or {}
    origin_port = (load(R/'settings.json') or {}).get('args', {}).get('origin_port')
    return dict(fill=dict(rate_per_s=fill.get('rate_per_s'), seconds=fill.get('elapsed_seconds'), peak=fill.get('peak'), **fill_cpu(R, ids, S)),
                fill_memory=(load(R/'fill-ten.ten.json') or {}).get('summary'), phases=phases, sweeps=sweeps(phases, origin_port),
                residency={k: {g: (load(R/f'{k}.json') or {}).get('vsc', {}).get(g) for g in GAUGES} for k in ('hot-residency',) if (R/f'{k}.json').exists()})

def purge(R, ids, S):
    s = load(R/'purge.summary.json') or {}
    w = s.get('window') or {}
    cp = s.get('cov_purge') or {}
    recs = records(R, 'purge')
    miss = miss_ns(R, 'purge')
    phase = paced_phase(R, 'purge', ids, S)
    args = (load(R/'settings.json') or {}).get('args', {})
    base_s = int(args.get('baseline_seconds') or 20)
    after_s = float(args.get('after_seconds') or 180)
    out = dict(cov_purge=cp, valid=phase['valid'], invalid_reasons=phase['invalid_reasons'], driver=phase['driver'],
               measured=phase['measured'], origin=s.get('origin_since_mark'))
    if not cp.get('sent_ns'):
        return out
    t0 = cp['sent_ns']; ack = cp['ack_ns']; keys = cp['keys']
    out['ack_seconds'] = (ack-t0)/1e9
    reads = [r for r in recs if r[5] == 0 and r[6] & MEASURED]
    base = [r for r in reads if t0-base_s*1_000_000_000 <= r[0] < t0]
    refills = sorted(r[2] for r in recs if r[5] == 2 and r[6] & OK)
    def frac_time(f):
        k = math.ceil(f*keys)
        return (refills[k-1]-t0)/1e9 if keys and len(refills) >= k else None
    t50, t95, t100 = frac_time(.5), frac_time(.95), frac_time(1.0)
    out.update(refreshed_keys=len(refills), refill_failures=sum(1 for r in recs if r[5] == 2 and not r[6] & OK),
               t50_s=t50, t95_s=t95, t100_s=t100,
               refill_rate_per_s=(len(refills)/((refills[-1]-ack)/1e9) if refills and refills[-1] > ack else None))
    tl = timeline(recs, w.get('measure_from'), w.get('end'), miss, origin_ns=t0)
    # Exactly the baseline's whole seconds before the send; a partial second
    # between the window start and the first of them is left out.
    base_p99s = [x['p99_ms'] for x in tl if -base_s <= x['second'] < 0 and x['p99_ms'] is not None]
    med_base = statistics.median(base_p99s) if base_p99s else None
    out['baseline'] = dict(reads=len(base), median_second_p99_ms=med_base,
                           from_schedule=pct([x for x in (sched_lat(r, miss) for r in base) if x is not None]))
    # Reads scheduled from the purge send until 95% of the affected
    # keys are refreshed; missed slots count at the miss threshold.
    if t95 is not None and t95 <= after_s:
        iv = [r for r in reads if t0 <= r[0] < t0+t95*1e9]
        lat = [x for x in (sched_lat(r, miss) for r in iv) if x is not None]
        out['until_95_refreshed'] = dict(interval_s=t95, p99_ms=p99(lat), samples=len(iv), ok=sum(1 for r in iv if r[6] & OK),
                             failures=sum(1 for r in iv if not r[6] & (OK | MISSED)), dropped_slots=sum(1 for r in iv if r[6] & MISSED),
                             valid=not any(not r[6] & OK for r in iv))
    else:
        out['until_95_refreshed'] = dict(interval_s=f'>{after_s:g} s' if t95 is None or t95 > after_s else t95, p99_ms=None)
    # Recovery: after the last disruption, five consecutive seconds
    # with p99 at or below 120% of the median baseline one-second p99 and at
    # least 99% of offered reads served fresh. A second is disrupted when it
    # fails either test.
    refreshed_by = {}
    for t in refills:
        k = (t-t0)//1_000_000_000
        refreshed_by[k] = refreshed_by.get(k, 0)+1
    after = []
    cum = 0
    for x in tl:
        if x['second'] < 0: continue
        cum += refreshed_by.get(x['second'], 0)
        x['refreshed_pct'] = round(100*cum/keys, 3) if keys else None
        x['disrupted'] = not (med_base is not None and x['p99_ms'] is not None and x['p99_ms'] <= 1.2*med_base
                              and x['fresh_pct'] is not None and x['fresh_pct'] >= 99)
        after.append(x)
    disrupted = [x['second'] for x in after if x['disrupted']]
    if not disrupted:
        rec = dict(undisturbed=True, unfinished=False, last_disrupted_s=None, recovered_at_s=0)
    else:
        last = disrupted[-1]
        good_after = sum(1 for x in after if x['second'] > last)
        rec = dict(undisturbed=False, last_disrupted_s=last, unfinished=good_after < 5,
                   recovered_at_s=(last+1) if good_after >= 5 else None, disrupted_seconds=len(disrupted))
    out['recovery'] = rec
    out['timeline'] = tl
    out['after_send_deltas'] = window_deltas(S, t0/1e9, w['end'], ids)
    b = out['after_send_deltas']
    if b:
        cc = b['cache_cpu_seconds']
        if isinstance(cc, float) and keys:
            out['cache_cpu_ms_per_refreshed_object'] = round(cc*1000/keys, 4)
        if keys:
            out['cache_cgroup_cpu_ms_per_refreshed_object'] = round(b['cache_cgroup_cpu_seconds']*1000/keys, 4)
        if keys and b.get('device_written_bytes') is not None:
            out['device_bytes_written_per_refreshed_object'] = round(b['device_written_bytes']/keys)
    pre = sample_before(S, t0/1e9)
    pk = [d for d in S if pre and pre['time'] <= d['time'] <= (w.get('end') or 0)]
    if pre and pk:
        out['extra_peak_memory_current'] = max(d['cgroup']['memory_current'] for d in pk)-pre['cgroup']['memory_current']
        out['extra_peak_without_file'] = max(d['cgroup']['without_file'] for d in pk)-pre['cgroup']['without_file']
    # Writer drainage, logical cleanup and physical reclamation, one second at
    # a time from the sampler (Hogan's queue and walker; store blocks).
    eng = []
    for d in S:
        if d['time'] < t0/1e9-base_s: continue
        v = d.get('vsc') or {}
        eng.append(dict(t=round(d['time']-t0/1e9, 1), memory_current=d['cgroup']['memory_current'], dir_allocated=(d.get('dir') or {}).get('total', {}).get('allocated'),
                        **{k.split('.')[-1]: v.get(k) for k in ('HOGAN.hogan.g_queue_items', 'HOGAN.hogan.g_walk_running', 'HOGAN.hogan.c_walk_pass',
                                                                  'HOGAN.hogan.c_walk_killed', 'HOGAN.hogan.c_walk_retired',
                                                                  'HOGAN.hogan.c_reaper_pass', 'HOGAN.hogan.c_reaper_killed', 'HOGAN.hogan.c_reaper_overflow',
                                                                  'HOGAN.hogan.g_tag_history_entries',
                                                                  'HOGAN.hogan.g_objects', 'FELLOW.fellow.g_dsk_bytes', 'MAIN.n_objectcore', 'MAIN.n_expired') if k in v}))
    out['engine_timeline'] = eng
    q = [e for e in eng if e['t'] >= 0 and (e.get('g_queue_items') or 0) > 0]
    out['writer_busy_last_seen_s'] = q[-1]['t'] if q else 0
    k = [e for e in eng if e.get('c_walk_killed') is not None]
    if k:
        last_change = None
        for a_, b_ in zip(k, k[1:]):
            if b_['c_walk_killed'] != a_['c_walk_killed']: last_change = b_['t']
        out['walker'] = dict(killed=k[-1]['c_walk_killed']-k[0]['c_walk_killed'], passes=(k[-1].get('c_walk_pass') or 0)-(k[0].get('c_walk_pass') or 0),
                             last_kill_change_s=last_change, running_at_end=k[-1].get('g_walk_running'))
    else:
        rk = [e for e in eng if e.get('c_reaper_killed') is not None]
        if rk:
            last_change = None
            for a_, b_ in zip(rk, rk[1:]):
                if b_['c_reaper_killed'] != a_['c_reaper_killed']: last_change = b_['t']
            out['reaper'] = dict(killed=rk[-1]['c_reaper_killed']-rk[0]['c_reaper_killed'],
                                 passes=(rk[-1].get('c_reaper_pass') or 0)-(rk[0].get('c_reaper_pass') or 0),
                                 overflows=(rk[-1].get('c_reaper_overflow') or 0)-(rk[0].get('c_reaper_overflow') or 0),
                                 last_kill_change_s=last_change)
    for name in ('purge-reuse', 'purge-collateral'):
        x = load(R/f'{name}.summary.json') or {}
        out[name] = dict(ids=x.get('ids'), covered=x.get('covered'), refused=x.get('origin_fetches_refused'))
    return out

RESTORE_LINE = re.compile(r'hogan: restored (\d+) objects \((\d+) moved to the newest ban\), skipped (\d+), in ([\d.]+) s: ([\d.]+) s cap scan, (?:([\d.]+) s waiting for the newest ban, )?([\d.]+) s loading')

def parse_stamped_start(stamped_lines, t_lo, t_hi=None):
    """Extract hogan_open() timing milestones for one start from
    cache-stamped.log. Vinyl's manager buffers child stderr until 'Child
    launched OK', so child_launch_s = t('Child launched OK') - t('Debug: Child
    (...) Started') measures full child startup + hogan_open(), and
    pre_loader_open_s = child_launch_s - restore_line['total_s'] isolates
    RocksDB open + cf_tag_gen scan & filter seed."""
    t_child_start, t_launched, rline = None, None, None
    for ts, text in stamped_lines:
        if t_lo is not None and ts < t_lo - 0.5: continue
        if t_hi is not None and ts >= t_hi - 0.5: break
        if t_child_start is None and 'Debug: Child (' in text and ') Started' in text:
            t_child_start = ts
        elif t_child_start is not None and t_launched is None and 'Child launched OK' in text:
            t_launched = ts
        m = RESTORE_LINE.search(text)
        if m:
            rline = dict(restored=int(m.group(1)), moved=int(m.group(2)), skipped=int(m.group(3)), total_s=float(m.group(4)),
                         cap_scan_s=float(m.group(5)), waiting_for_newest_ban_s=(float(m.group(6)) if m.group(6) else None),
                         loading_s=float(m.group(7)), stamped_at=ts)
    launch_s = round(t_launched - t_child_start, 4) if t_child_start is not None and t_launched is not None else None
    pre_loader_s = round(launch_s - rline['total_s'], 4) if launch_s is not None and rline is not None else None
    return dict(child_started_at=t_child_start, child_launched_at=t_launched,
                child_launch_s=launch_s, pre_loader_open_s=pre_loader_s, restore_line=rline)

def restart(R, ids, S):
    r = load(R/'restart.json') or {}
    r2 = load(R/'second-restart.json')
    log = (R/'cache.log').read_text(errors='replace') if (R/'cache.log').exists() else ''
    lines = []
    for m in RESTORE_LINE.finditer(log):
        lines.append(dict(restored=int(m.group(1)), moved=int(m.group(2)), skipped=int(m.group(3)), total_s=float(m.group(4)),
                          cap_scan_s=float(m.group(5)), waiting_for_newest_ban_s=(float(m.group(6)) if m.group(6) else None),
                          loading_s=float(m.group(7))))
    stamped = []
    sp = R/'cache-stamped.log'
    if sp.exists():
        for raw in sp.read_text(errors='replace').splitlines():
            parts = raw.split(' ', 1)
            if len(parts) == 2:
                try: stamped.append((float(parts[0]), parts[1]))
                except ValueError: pass
    t1 = r.get('start_time')
    t2 = (r2 or {}).get('start_time')
    st1 = parse_stamped_start(stamped, t1, t2) if stamped and t1 else {}
    st2 = parse_stamped_start(stamped, t2, None) if stamped and t2 else {}
    rb = load(R/'restart-readback.summary.json') or {}
    fill = load(R/'fill.summary.json') or {}
    synth = load(R/'restart-synthetic-purges.summary.json') or {}
    n = r.get('objects')
    first_rl = st1.get('restore_line') or (lines[0] if lines else None)
    checked = (first_rl['restored'] + first_rl['skipped']) if first_rl else None
    after = {k: v for k, v in (r.get('after') or {}).items() if k != 'ten'}
    if after.get('tag_digests_checked'):
        after['filter_skip_pct'] = round(100*(after.get('tag_filter_skip') or 0)/after['tag_digests_checked'], 3)
    sec = None
    if r2:
        rl2 = st2.get('restore_line') or (lines[1] if len(lines) > 1 else None)
        a2 = dict(r2.get('after') or {})
        if a2.get('tag_digests_checked'):
            a2['filter_skip_pct'] = round(100*(a2.get('tag_filter_skip') or 0)/a2['tag_digests_checked'], 3)
        sec = dict(objects_limit=r2.get('objects_limit'), child_stop_s=r2.get('child_stop_seconds'),
                   manager_stop_s=r2.get('manager_stop_seconds'), restore_ended_s=r2.get('restore_ended_s'),
                   child_launch_s=st2.get('child_launch_s'), pre_loader_open_s=st2.get('pre_loader_open_s'),
                   restore_line=rl2, after=a2)
    out = dict(objects=n, kill=r.get('kill'), restart_synthetic_purges=r.get('restart_synthetic_purges'),
               restart_purge_tag=r.get('restart_purge_tag'), stop_command=r.get('stop_command'),
               child_stop_s=r.get('child_stop_seconds'), manager_stop_s=r.get('manager_stop_seconds'),
               child_started_s=r.get('child_started_s'), counters_visible_s=r.get('counters_visible_s'),
               restore_ended_s=r.get('restore_ended_s'),
               child_launch_s=st1.get('child_launch_s'), pre_loader_open_s=st1.get('pre_loader_open_s'),
               restore_log_lines=lines, restore_line=first_rl,
               restore_us_per_object=(round(1e6*first_rl['total_s']/first_rl['restored'], 3) if first_rl and first_rl['restored'] else None),
               restore_us_per_checked_object=(round(1e6*first_rl['total_s']/checked, 3) if first_rl and checked else None),
               restore_ended_us_per_object=(round(1e6*r['restore_ended_s']/n, 3) if n and r.get('restore_ended_s') else None),
               probe=r.get('probe'), probe_origin=r.get('probe_origin'), after=after,
               purged_dead_probe=r.get('purged_dead_probe'),
               synthetic_purges=({k: synth.get(k) for k in ('synthetic_count', 'purges_per_s', 'elapsed_seconds', 'purge_retries', 'purge_failures', 'latency')} if synth else None),
               second_restart=sec,
               readback=dict(ids=rb.get('ids'), covered=rb.get('covered'), refused=rb.get('origin_fetches_refused'), exit=rb.get('exit'),
                             seconds=rb.get('elapsed_seconds')),
               fill=dict(rate_per_s=fill.get('rate_per_s'), seconds=fill.get('elapsed_seconds'), **fill_cpu(R, ids, S)),
               startup_warning=[l for l in log.splitlines() if 'more than half of the' in l])
    return out

def stage_snap(R, name):
    tn = load(R/f'{name}.ten.json')
    if not tn: return None
    sm, last = tn['summary'], tn['captures'][-1]
    v = last.get('vsc') or {}
    return dict(memory_current_mib=round(sm['memory_current']['median']/2**20, 2),
                without_file_mib=round(sm['without_file']['median']/2**20, 2),
                rss_mib=round(sm['rss']['median']/2**20, 2),
                pss_mib=round(sm['pss']['median']/2**20, 2),
                dir_allocated_mib=round(sm['dir_allocated']['median']/2**20, 2),
                memory_current=sm['memory_current']['median'],
                without_file=sm['without_file']['median'],
                rss=sm['rss']['median'], pss=sm['pss']['median'],
                dir_allocated=sm['dir_allocated']['median'],
                store_kinds=last['dir']['kinds'],
                gauges={k: v.get(k) for k in GAUGES if k in v},
                counters={k: v.get(k) for k in ('HOGAN.hogan.c_cap_nuke_objects', 'HOGAN.hogan.c_cap_nuke_disk',
                                                'HOGAN.hogan.c_cap_over', 'HOGAN.hogan.c_walk_pass', 'HOGAN.hogan.c_walk_killed',
                                                'HOGAN.hogan.c_reaper_pass', 'HOGAN.hogan.c_reaper_killed', 'HOGAN.hogan.c_reaper_overflow',
                                                'HOGAN.hogan.c_delete', 'MAIN.n_lru_nuked', 'MAIN.n_expired') if k in v})

def slice_paced(recs, t0, t1, miss):
    rs = [r for r in recs if r[5] == 0 and t0*1e9 <= r[0] < t1*1e9]
    ok = [r for r in rs if r[6] & OK]
    lat = [x for x in (sched_lat(r, miss) for r in rs) if x is not None]
    return dict(offered=len(rs), ok=len(ok), missed=sum(1 for r in rs if r[6] & MISSED),
                failed=sum(1 for r in rs if not r[6] & (OK | MISSED)),
                stale=sum(1 for r in rs if r[6] & STALE),
                from_schedule=pct(lat), from_send=pct([r[2]-r[1] for r in ok]))

def cold_purge(R, ids, S):
    cp = load(R/'cold-purge.json') or {}
    pre = stage_snap(R, 'pre-purge')
    mid = stage_snap(R, 'post-purge')
    post = stage_snap(R, 'post-insert')
    f0 = load(R/'fill-initial.summary.json') or {}
    f1 = load(R/'fill-new.summary.json') or {}
    out = dict(objects=cp.get('objects'), new_objects=cp.get('new_objects'), coverage=cp.get('coverage'),
               has_walker=cp.get('has_walker'), walk_wait=cp.get('walk_wait'),
               has_reaper=cp.get('has_reaper'), reaper_wait=cp.get('reaper_wait'),
               fill_initial=dict(rate_per_s=f0.get('rate_per_s'), seconds=f0.get('elapsed_seconds')),
               fill_new=dict(rate_per_s=f1.get('rate_per_s'), seconds=f1.get('elapsed_seconds'), latency=f1.get('latency'),
                             window=cp.get('fill_new_window')),
               stages=dict(pre_purge=pre, post_purge=mid, post_insert=post),
               retention=cp.get('retention'))
    if pre and mid:
        out['post_purge_delta'] = dict(
            memory_current_mib=round((mid['memory_current'] - pre['memory_current'])/2**20, 2),
            rss_mib=round((mid['rss'] - pre['rss'])/2**20, 2),
            pss_mib=round((mid['pss'] - pre['pss'])/2**20, 2),
            dir_allocated_mib=round((mid['dir_allocated'] - pre['dir_allocated'])/2**20, 2),
            objects_delta=(mid['gauges'].get('HOGAN.hogan.g_objects') or 0) - (pre['gauges'].get('HOGAN.hogan.g_objects') or 0),
            live_bytes_mib=round(((mid['gauges'].get('HOGAN.hogan.g_live_bytes') or 0) - (pre['gauges'].get('HOGAN.hogan.g_live_bytes') or 0))/2**20, 2))
    if mid and post:
        c0, c1 = mid['counters'], post['counters']
        out['insert_cap_deltas'] = {k: c1[k] - c0[k] for k in c1 if k in c0}
    if (R/'cold-walk-hot.summary.json').exists():
        w1 = paced_phase(R, 'cold-walk-hot', ids, S)
        s1 = load(R/'cold-walk-hot.summary.json') or {}
        covp = s1.get('cov_purge') or {}
        recs1 = records(R, 'cold-walk-hot')
        miss1 = miss_ns(R, 'cold-walk-hot')
        win1 = s1.get('window') or {}
        if covp.get('sent_ns') and win1.get('measure_from') and win1.get('end'):
            t_p = covp['sent_ns']/1e9
            w1['pre_purge_slice'] = slice_paced(recs1, win1['measure_from'], t_p, miss1)
            w1['post_purge_slice'] = slice_paced(recs1, t_p, win1['end'], miss1)
            w1['post_purge_deltas'] = window_deltas(S, t_p, win1['end'], ids, recs1)
            tl = timeline(recs1, win1['measure_from'], win1['end'], miss1, origin_ns=covp['sent_ns'])
            after_p99s = [x['p99_ms'] for x in tl if x['second'] >= 0 and x['p99_ms'] is not None]
            w1['post_purge_max_1s_p99_ms'] = round(max(after_p99s), 4) if after_p99s else None
            # Detect active walker/reaper interval (legacy g_walk_running / c_walk_killed
            # or Stage 5A c_reaper_killed / c_reaper_pass advancing).
            wsamps = [d for d in S if t_p <= d['time'] <= win1['end'] and d.get('vsc')]
            pre_s = sample_before(S, t_p)
            pre_v = (pre_s.get('vsc') or {}) if pre_s else {}
            walk_ts = []
            prev_k = pre_v.get('HOGAN.hogan.c_walk_killed')
            prev_rk = pre_v.get('HOGAN.hogan.c_reaper_killed')
            prev_rp = pre_v.get('HOGAN.hogan.c_reaper_pass')
            for d in wsamps:
                vv = d['vsc']
                wk = vv.get('HOGAN.hogan.c_walk_killed')
                rk = vv.get('HOGAN.hogan.c_reaper_killed')
                rp = vv.get('HOGAN.hogan.c_reaper_pass')
                legacy_active = bool(vv.get('HOGAN.hogan.g_walk_running')) or (prev_k is not None and wk is not None and wk > prev_k)
                reaper_active = ((prev_rk is not None and rk is not None and rk > prev_rk) or
                                 (prev_rp is not None and rp is not None and rp > prev_rp))
                if legacy_active or reaper_active:
                    walk_ts.append(d['time'])
                prev_k, prev_rk, prev_rp = wk, rk, rp
            if walk_ts:
                wt0, wt1 = max(t_p, walk_ts[0] - 1.0), min(win1['end'], walk_ts[-1] + 1.0)
                w1['during_walk_window'] = dict(start_s=round(wt0 - t_p, 2), end_s=round(wt1 - t_p, 2), duration_s=round(wt1 - wt0, 2))
                w1['during_walk_slice'] = slice_paced(recs1, wt0, wt1, miss1)
                w1['during_walk_deltas'] = window_deltas(S, wt0, wt1, ids, recs1)
        out['window1_walk_hot'] = w1
    if (R/'cold-insert-hot.summary.json').exists():
        w2 = paced_phase(R, 'cold-insert-hot', ids, S)
        s2 = load(R/'cold-insert-hot.summary.json') or {}
        recs2 = records(R, 'cold-insert-hot')
        miss2 = miss_ns(R, 'cold-insert-hot')
        win2 = s2.get('window') or {}
        fw = cp.get('fill_new_window') or {}
        if fw.get('start') and fw.get('end') and win2.get('measure_from'):
            ft0, ft1 = fw['start'], fw['end']
            w2['pre_insert_slice'] = slice_paced(recs2, win2['measure_from'], ft0, miss2)
            w2['during_fill_new_slice'] = slice_paced(recs2, ft0, ft1, miss2)
            base_nuke = (mid or {}).get('counters', {}).get('HOGAN.hogan.c_cap_nuke_objects') or 0
            first_nuke_t = next((d['time'] for d in S if ft0 <= d['time'] <= ft1 and
                                 ((d.get('vsc') or {}).get('HOGAN.hogan.c_cap_nuke_objects') or 0) > base_nuke), None)
            cap_t0 = first_nuke_t if first_nuke_t is not None else (ft0 + (ft1 - ft0)/2)
            w2['cap_evict_start_s'] = round(cap_t0 - ft0, 2)
            w2['cap_evict_detected'] = first_nuke_t is not None
            w2['during_cap_evict_slice'] = slice_paced(recs2, cap_t0, ft1, miss2)
        out['window2_insert_hot'] = w2
    return out

def old_objects(R, ids, S):
    out = reads(R, ids, S)
    ref = load(R/'refill-class-groups.summary.json') or {}
    syn = load(R/'synthetic-purges.summary.json') or {}
    out['refill_class_groups'] = {k: ref.get(k) for k in ('class', 'groups', 'affected', 'purges_per_s', 'refill_rate_per_s', 'purge_seconds', 'refill_seconds')}
    out['synthetic_purges'] = {k: syn.get(k) for k in ('synthetic_count', 'purges_per_s', 'elapsed_seconds', 'purge_retries', 'purge_failures', 'latency')}
    out['post_purges'] = stage_snap(R, 'post-purges')
    for label, p in (out.get('phases') or {}).items():
        cd = (p.get('window_deltas') or {}).get('counter_deltas') or {}
        chk = cd.get('HOGAN.hogan.c_tag_digests_checked')
        if chk:
            sk = cd.get('HOGAN.hogan.c_tag_filter_skip') or 0
            lk = cd.get('HOGAN.hogan.c_tag_gen_lookup') or 0
            p['tag_filter'] = dict(digests_checked=chk, filter_skip=sk, skip_pct=round(100*sk/chk, 3),
                                   gen_lookup=lk, gen_match=cd.get('HOGAN.hogan.c_tag_gen_match') or 0,
                                   stale_read=cd.get('HOGAN.hogan.c_tag_stale_read') or 0)
    return out

def reaper_load(R, ids, S):
    rl = load(R/'reaper-load.json') or {}
    fill = load(R/'fill.summary.json') or {}
    phase_meta = rl.get('phase_meta') or {}
    phases = {}
    for name in ('load-baseline', 'load-broad', 'load-trickle', 'load-overflow'):
        if not (R/f'{name}.summary.json').exists():
            continue
        p = paced_phase(R, name, ids, S)
        s = load(R/f'{name}.summary.json') or {}
        w = s.get('window') or {}
        recs = records(R, name)
        miss = miss_ns(R, name)
        all_p99s = [x['p99_ms'] for x in (p.get('timeline') or []) if x['p99_ms'] is not None]
        p['max_1s_p99_ms'] = round(max(all_p99s), 4) if all_p99s else None
        if name == 'load-broad':
            covp = s.get('cov_purge') or {}
            if covp.get('sent_ns') and w.get('measure_from') and w.get('end'):
                t_p = covp['sent_ns']/1e9
                if w['measure_from'] < t_p < w['end']:
                    p['pre_purge_slice'] = slice_paced(recs, w['measure_from'], t_p, miss)
                    p['post_purge_slice'] = slice_paced(recs, t_p, w['end'], miss)
                    p['post_purge_deltas'] = window_deltas(S, t_p, w['end'], ids, recs)
                    tl = timeline(recs, w['measure_from'], w['end'], miss, origin_ns=covp['sent_ns'])
                    after_p99s = [x['p99_ms'] for x in tl if x['second'] >= 0 and x['p99_ms'] is not None]
                    p['post_purge_max_1s_p99_ms'] = round(max(after_p99s), 4) if after_p99s else None
                    rsamps = [d for d in S if t_p <= d['time'] <= w['end'] and d.get('vsc')]
                    pre_s = sample_before(S, t_p)
                    pre_v = (pre_s.get('vsc') or {}) if pre_s else {}
                    prev_rk = pre_v.get('HOGAN.hogan.c_reaper_killed')
                    prev_rp = pre_v.get('HOGAN.hogan.c_reaper_pass')
                    reap_ts = []
                    for d in rsamps:
                        vv = d['vsc']
                        rk = vv.get('HOGAN.hogan.c_reaper_killed')
                        rp = vv.get('HOGAN.hogan.c_reaper_pass')
                        if ((prev_rk is not None and rk is not None and rk > prev_rk) or
                                (prev_rp is not None and rp is not None and rp > prev_rp)):
                            reap_ts.append(d['time'])
                        prev_rk, prev_rp = rk, rp
                    if reap_ts:
                        rt0, rt1 = max(t_p, reap_ts[0] - 1.0), min(w['end'], reap_ts[-1] + 1.0)
                        p['during_reaper_window'] = dict(start_s=round(rt0 - t_p, 2), end_s=round(rt1 - t_p, 2),
                                                         duration_s=round(rt1 - rt0, 2))
                        p['during_reaper_slice'] = slice_paced(recs, rt0, rt1, miss)
                        p['during_reaper_deltas'] = window_deltas(S, rt0, rt1, ids, recs)
        elif name == 'load-overflow':
            ovf = s.get('overflow_purge') or {}
            p['overflow_purge'] = ovf
            if ovf.get('started') and w.get('measure_from') and w.get('end'):
                t_p = ovf['started']
                if w['measure_from'] < t_p < w['end']:
                    p['pre_purge_slice'] = slice_paced(recs, w['measure_from'], t_p, miss)
                    p['post_purge_slice'] = slice_paced(recs, t_p, w['end'], miss)
                    p['post_purge_deltas'] = window_deltas(S, t_p, w['end'], ids, recs)
                    tl = timeline(recs, w['measure_from'], w['end'], miss, origin_ns=int(t_p*1e9))
                    after_p99s = [x['p99_ms'] for x in tl if x['second'] >= 0 and x['p99_ms'] is not None]
                    p['post_purge_max_1s_p99_ms'] = round(max(after_p99s), 4) if after_p99s else None
        if name in phase_meta:
            p['phase_meta'] = phase_meta[name]
        phases[name] = p
    return dict(objects=rl.get('objects'), load_set=rl.get('load_set'), load_rate=rl.get('load_rate'),
                phases_requested=rl.get('phases'), has_reaper=rl.get('has_reaper'),
                fill=dict(rate_per_s=fill.get('rate_per_s'), seconds=fill.get('elapsed_seconds'),
                          peak=fill.get('peak'), **fill_cpu(R, ids, S)),
                fill_memory=(load(R/'fill-ten.ten.json') or {}).get('summary'),
                phase_meta=phase_meta, phases=phases)

def simple(R, ids, S):
    out = {}
    for p in sorted(R.glob('*.summary.json')):
        s = load(p) or {}
        out[p.name[:-len('.summary.json')]] = {k: s.get(k) for k in ('action', 'exit', 'ok', 'errors', 'stale', 'missed', 'late', 'xkey_leaks',
                                                                      'purge_failures', 'purge_count_mismatches', 'covered', 'ids', 'origin_fetches_refused',
                                                                      'purges', 'measured', 'origin_since_mark', 'rate_per_s', 'reconnects')}
    for x in ('negative-control.json', 'refused-fetch.json', 'ramcheck.json', 'purge-refused.json', 'fill-loss.json'):
        if (R/x).exists(): out[x[:-5]] = load(R/x)
    return out

BUILD_KEYS = ('image', 'image_id', 'hogan_commit', 'hogan_dirty', 'hogan_debug', 'harness_commit', 'harness_dirty')

def record(text):
    """The key=value lines run.sh writes to run.txt, one pair per line."""
    out = {}
    for line in text.splitlines():
        if re.match(r'[a-z_]+=', line) and ' ' not in line.split('=', 1)[0]:
            k, v = line.split('=', 1)
            out.setdefault(k, v)
    return out

def analyze(R):
    R = pathlib.Path(R)
    st = load(R/'settings.json') or {}
    args = st.get('args', {})
    ids = store_ids(R)
    S = samples(R)
    run = (R/'run.txt').read_text() if (R/'run.txt').exists() else ''
    m = re.match(r'run=(\S+)', run)
    res = load(R/'result.json') or {}
    rec = record(run)
    out = dict(run=m.group(1) if m else R.name, config=args.get('config'), type=args.get('type'), args=args, result=res,
               build={k: rec.get(k) for k in BUILD_KEYS}, cpu_pinning=rec.get('cpu_pinning'),
               # Include shutdown and runtime-library failures in the verdict,
               # even when the workload itself completed successfully.
               run_ok=bool(res.get('ok')) and not re.search(r'io_uring_check=(?!ok)|mapped_library_check=(?!ok)|stop_command_exit=[^0]|manager_gone=(?!yes)|'
                                                            r'child_death_lines=[^0]|final_exit=[^0]', run),
               run_txt=run, sampler=sampler_completeness(R, S), layout=load(R/'layout.json'), store_device=ids[0], store_disk_majmin=ids[1])
    kind = args.get('type')
    out['detail'] = (dict(sizing=sizing, reads=reads, calibration=reads, purge=purge, restart=restart,
                          **{'cold-purge': cold_purge, 'old-objects': old_objects, 'reaper-load': reaper_load}).get(kind, simple))(R, ids, S)
    if kind in ('smoke', 'ramcheck', 'purge', 'reads', 'calibration', 'restart', 'cold-purge', 'old-objects', 'reaper-load'):
        out['steps'] = simple(R, ids, S)
    (R/'summary.json').write_text(json.dumps(out, indent=1, default=str))
    t = table(out)
    (R/'table.txt').write_text(t)
    print(t)

def fmt(x):
    if x is None: return '-'
    if isinstance(x, float): return f'{x:,.3f}'
    if isinstance(x, int) and abs(x) >= 10000: return f'{x:,}'
    return str(x)

def table(S):
    b = S.get('build') or {}
    L = [f"run {S['run']} config {S['config']} type {S['type']}",
         f"image {b.get('image')} {(b.get('image_id') or '')[:19]}; hogan {(b.get('hogan_commit') or '')[:12]} dirty {b.get('hogan_dirty')} "
         f"debug build {b.get('hogan_debug')}; harness {(b.get('harness_commit') or '')[:12]} dirty {b.get('harness_dirty')}",
         f"cpu pinning: {S.get('cpu_pinning')}",
         f"result ok: {(S['result'] or {}).get('ok')}; run ok: {S.get('run_ok')}; failures: {len((S['result'] or {}).get('failures') or [])}; notes: {len((S['result'] or {}).get('notes') or [])}",
         f"drain timeouts: {(S['result'] or {}).get('drain_timeouts')}",
         f"sampler: {S['sampler']}", f"store device: {S.get('store_device')} (io.stat {S.get('store_disk_majmin')})"]
    m = re.search(r'stop_command_exit=.*', S['run_txt'] or '')
    if m: L.append(m.group(0))
    D = S['detail']
    if S['type'] == 'sizing':
        L.append('n | verified | fill/s | mem.current median (min-max) MiB | without file MiB | RSS MiB | PSS MiB | peak during fill MiB | store allocated / apparent GiB | probe')
        for r in D['checkpoints']:
            mm = r['memory']
            L.append(' | '.join(fmt(x) for x in (r['n'], r['verified'], r['fill_rate_per_s'],
                     f"{mm['memory_current']['median']/2**20:,.1f} ({mm['memory_current']['min']/2**20:,.1f}-{mm['memory_current']['max']/2**20:,.1f})",
                     mm['without_file']['median']/2**20, mm['rss']['median']/2**20, mm['pss']['median']/2**20,
                     (r['peak_during_fill'] or {}).get('memory_current', 0)/2**20,
                     f"{r['store_total']['allocated']/2**30:,.2f} / {r['store_total']['apparent']/2**30:,.2f}", r['probe'])))
        L.append(f"end: {D['end']}")
        L.append(f"audit: {json.dumps({k: v for k, v in D['audit'].items() if k != 'window'}, default=str)}")
        if 'malloc_fit' in D: L.append(f"malloc fit: {json.dumps(D['malloc_fit'], default=str)}")
    elif S['type'] in ('reads', 'calibration', 'old-objects'):
        L.append(f"fill: {D['fill']}")
        if S['type'] == 'old-objects':
            L.append(f"refill_class_groups: {D.get('refill_class_groups')}")
            L.append(f"synthetic_purges: {D.get('synthetic_purges')}")
            if D.get('post_purges'):
                pp = D['post_purges']
                L.append(f"post_purges: mem={pp['memory_current_mib']} MiB rss={pp['rss_mib']} MiB dir={pp['dir_allocated_mib']} MiB entries={pp['gauges'].get('HOGAN.hogan.g_tag_history_entries')}")
        L.append('phase | valid | offered/s | delivered/s | ok | missed | late | by added workers | failed | sched p50/p99/p99.9 ms | send p99 ms | cache-main CPU s/1000 | cgroup CPU s/1000 | herd/req | dev writes/s | origin req')
        for k, p in D['phases'].items():
            wd = p.get('window_deltas') or {}
            if p['kind'] == 'paced':
                fs, ms = p['from_schedule'], p['measured']
                L.append(' | '.join(fmt(x) for x in (k, p['valid'], p.get('offered_per_s'), p.get('delivered_per_s'), ms['ok'], ms['missed'], ms['late'], ms['by_added_workers'],
                         ms['failed'], f"{fs.get('p50_ms')}/{fs.get('p99_ms')}/{fs.get('p999_ms')}", p['from_send'].get('p99_ms'),
                         wd.get('cache_cpu_s_per_1000_requests'), wd.get('cache_cgroup_cpu_s_per_1000_requests'), wd.get('sess_herd_per_request'),
                         wd.get('device_writes_per_s'), (p.get('origin') or {}).get('requests'))))
            else:
                ms = p.get('measured') or {}
                L.append(f"{k} closed ({p['clients']} clients): valid {p['valid']} throughput/s {fmt(ms.get('throughput_rps'))} latency {ms.get('latency')} "
                         f"cache-main CPU s/1000 {wd.get('cache_cpu_s_per_1000_requests')} cgroup CPU s/1000 {wd.get('cache_cgroup_cpu_s_per_1000_requests')} driver CPU {fmt(p.get('driver_cpu_seconds'))}")
            if p.get('tag_filter'):
                L.append(f"   tag_filter: {json.dumps(p['tag_filter'])}")
            if p.get('invalid_reasons'): L.append(f"   invalid: {'; '.join(p['invalid_reasons'])}")
        for k, v in D['sweeps'].items():
            L.append(f"sweep {k}: highest clean rate {fmt(v['highest_clean_rate'])}")
    elif S['type'] == 'cold-purge':
        for k in ('objects', 'new_objects', 'coverage', 'has_walker', 'walk_wait', 'has_reaper', 'reaper_wait', 'fill_initial', 'fill_new',
                  'post_purge_delta', 'insert_cap_deltas', 'retention'):
            L.append(f"{k}: {json.dumps(D.get(k), default=str)}")
        for st_name in ('pre_purge', 'post_purge', 'post_insert'):
            st = (D.get('stages') or {}).get(st_name)
            if st:
                L.append(f"stage {st_name}: mem={st['memory_current_mib']} MiB rss={st['rss_mib']} MiB pss={st['pss_mib']} MiB dir={st['dir_allocated_mib']} MiB objects={st['gauges'].get('HOGAN.hogan.g_objects')} objcore={st['gauges'].get('MAIN.n_objectcore')} live_mib={round((st['gauges'].get('HOGAN.hogan.g_live_bytes') or 0)/2**20, 2)} reg_mib={round((st['gauges'].get('HOGAN.hogan.g_tag_registry_bytes') or 0)/2**20, 2)}")
        if D.get('window1_walk_hot'):
            w1 = D['window1_walk_hot']
            dw = ((w1.get('during_walk_slice') or {}).get('from_schedule') or {}).get('p99_ms')
            L.append(f"window1_walk_hot: valid={w1['valid']} pre_p99={((w1.get('pre_purge_slice') or {}).get('from_schedule') or {}).get('p99_ms')} post_p99={((w1.get('post_purge_slice') or {}).get('from_schedule') or {}).get('p99_ms')} during_walk_p99={dw} max_1s_p99={w1.get('post_purge_max_1s_p99_ms')} post_cpu_s={((w1.get('post_purge_deltas') or {}).get('cache_cgroup_cpu_seconds'))}")
        if D.get('window2_insert_hot'):
            w2 = D['window2_insert_hot']
            L.append(f"window2_insert_hot: valid={w2['valid']} pre_p99={((w2.get('pre_insert_slice') or {}).get('from_schedule') or {}).get('p99_ms')} fill_p99={((w2.get('during_fill_new_slice') or {}).get('from_schedule') or {}).get('p99_ms')} cap_evict_p99={((w2.get('during_cap_evict_slice') or {}).get('from_schedule') or {}).get('p99_ms')}")
    elif S['type'] == 'reaper-load':
        L.append(f"objects={D.get('objects')} load_set={D.get('load_set')} load_rate={D.get('load_rate')} has_reaper={D.get('has_reaper')} phases={D.get('phases_requested')}")
        L.append(f"fill: {D.get('fill')}")
        L.append('phase | valid | offered/s | delivered/s | ok | missed | late | failed | sched p50/p99/p99.9 ms | max 1s p99 ms | send p99 ms | cgroup CPU s | cgroup CPU s/1000 | cgroup read/write MiB | reaper pass/kill/ovf')
        for k, p in (D.get('phases') or {}).items():
            wd = p.get('window_deltas') or {}
            cd = wd.get('counter_deltas') or {}
            fs, ms = p['from_schedule'], p['measured']
            max1s = p.get('post_purge_max_1s_p99_ms') if p.get('post_purge_max_1s_p99_ms') is not None else p.get('max_1s_p99_ms')
            rb, wb = wd.get('cgroup_read_bytes'), wd.get('cgroup_written_bytes')
            rw = f"{rb/2**20:,.1f}/{wb/2**20:,.1f}" if rb is not None and wb is not None else '-'
            rp = f"{cd.get('HOGAN.hogan.c_reaper_pass', '-')}/{cd.get('HOGAN.hogan.c_reaper_killed', '-')}/{cd.get('HOGAN.hogan.c_reaper_overflow', '-')}"
            L.append(' | '.join(fmt(x) for x in (
                k, p['valid'], p.get('offered_per_s'), p.get('delivered_per_s'), ms['ok'], ms['missed'], ms['late'], ms['failed'],
                f"{fs.get('p50_ms')}/{fs.get('p99_ms')}/{fs.get('p999_ms')}", max1s, p['from_send'].get('p99_ms'),
                wd.get('cache_cgroup_cpu_seconds'), wd.get('cache_cgroup_cpu_s_per_1000_requests'), rw, rp)))
            if p.get('pre_purge_slice') or p.get('post_purge_slice') or p.get('during_reaper_slice'):
                pre_p99 = ((p.get('pre_purge_slice') or {}).get('from_schedule') or {}).get('p99_ms')
                post_p99 = ((p.get('post_purge_slice') or {}).get('from_schedule') or {}).get('p99_ms')
                dr_p99 = ((p.get('during_reaper_slice') or {}).get('from_schedule') or {}).get('p99_ms')
                L.append(f"   slices: pre_p99={pre_p99} post_p99={post_p99} post_max_1s_p99={p.get('post_purge_max_1s_p99_ms')} during_reaper_p99={dr_p99} during_reaper_window={json.dumps(p.get('during_reaper_window'))}")
            if p.get('phase_meta'):
                L.append(f"   phase_meta: {json.dumps(p['phase_meta'], default=str)}")
            if p.get('invalid_reasons'):
                L.append(f"   invalid: {'; '.join(p['invalid_reasons'])}")
    elif S['type'] == 'fill-loss':
        f = D.get('fill-loss') or {}
        rb = f.get('readback') or {}
        received_label = 'received MiB/s' if 'response_body_bytes' in f else 'nominal attempted MiB/s'
        L.append('objects | body bytes | clients | fill s | attempts/s | '+received_label+' | saved MiB/s | device MiB/s | origin fetches | waited for queue room | refused for full queue | save operations | attempts minus save operations | not served at read-back')
        L.append(' | '.join(fmt(x) for x in (f.get('objects'), f.get('body_size'), f.get('fill_workers'), f.get('fill_seconds'), f.get('fill_rate_per_s'),
                 f.get('fill_mib_per_s'), f.get('saved_mib_per_s'), f.get('device_mib_per_s'), f.get('origin_fetches'), f.get('waited_for_queue_room'), f.get('turned_away_queue_full'),
                 f.get('saved'), f.get('attempts_minus_save_operations', f.get('not_saved')), rb.get('not_served'))))
        if 'fill_failed' in f:
            for k in ('fill_ok', 'fill_failed', 'fill_failed_transport', 'fill_failed_truncated', 'fill_failed_status', 'fill_failed_status_codes', 'keys_not_fetched', 'fetch_failed', 'n_lru_limited'):
                L.append(f"{k}: {json.dumps(f.get(k), default=str)}")
        for k in ('successful_requests_per_s', 'attempted_mib_per_s', 'response_body_bytes', 'successful_mib_per_s', 'saved_deletions', 'cancelled_saves', 'fill_rate_limit', 'keys_fetched_more_than_once', 'not_kept_counters', 'objects_after_drain', 'unsaved_bytes_after_drain', 'n_expired', 'n_lru_nuked', 'drained', 'counters'):
            L.append(f"{k}: {json.dumps(f.get(k), default=str)}")
    elif S['type'] == 'purge':
        for k in ('valid', 'invalid_reasons', 'cov_purge', 'ack_seconds', 't50_s', 't95_s', 't100_s', 'refill_rate_per_s', 'refreshed_keys',
                  'refill_failures', 'baseline', 'until_95_refreshed', 'recovery', 'cache_cpu_ms_per_refreshed_object', 'cache_cgroup_cpu_ms_per_refreshed_object',
                  'device_bytes_written_per_refreshed_object',
                  'extra_peak_memory_current', 'writer_busy_last_seen_s', 'walker', 'reaper', 'purge-reuse', 'purge-collateral', 'origin', 'measured', 'driver'):
            L.append(f"{k}: {json.dumps(D.get(k), default=str)}")
    else:
        for k, v in D.items():
            L.append(f"{k}: {json.dumps(v, default=str)}")
    return '\n'.join(L)+'\n'

def pairs(r1, r2):
    """Repeatability: 100 x |run2 - run1| / mean per metric, workload and
    rate; the absolute difference where the mean is zero. A metric is left
    as a gap, with the reason, when either run failed or either phase is
    invalid."""
    a, b = load(pathlib.Path(r1)/'summary.json'), load(pathlib.Path(r2)/'summary.json')
    metrics = pairs_metrics
    ma, mb = metrics(a), metrics(b)
    run_gap = [f"run {S['run']} failed" for S in (a, b) if not S.get('run_ok')]
    rows = []
    for k in ma:
        (x, wx), (y, wy) = ma[k], mb.get(k, (None, 'missing in run 2'))
        reasons = run_gap + [w for w in (wx, wy) if w]
        if reasons or not isinstance(x, (int, float)) or not isinstance(y, (int, float)):
            rows.append(dict(metric=k, run1=x, run2=y, gap=reasons or ['not a number in one run']))
            continue
        mean = (x+y)/2
        rows.append(dict(metric=k, run1=x, run2=y, diff_pct=(100*abs(y-x)/mean if mean else None), abs_diff=(abs(y-x) if not mean else None)))
    return rows

def pairs_metrics(S):
        out = {}
        D = S['detail']
        for k, p in (D.get('phases') or {}).items():
            why = None if p.get('valid') else 'phase invalid: ' + '; '.join(p.get('invalid_reasons') or ['closed loop failed'])
            wd = p.get('window_deltas') or {}
            if p['kind'] == 'paced':
                out[f'{k} p99 from schedule ms'] = (p['from_schedule'].get('p99_ms'), why)
                out[f'{k} p50 from schedule ms'] = (p['from_schedule'].get('p50_ms'), why)
                out[f'{k} p99.9 from schedule ms'] = (p['from_schedule'].get('p999_ms'), why)
                out[f'{k} cache-main CPU s per 1000 requests'] = (wd.get('cache_cpu_s_per_1000_requests'), why)
                out[f'{k} cgroup CPU s per 1000 requests'] = (wd.get('cache_cgroup_cpu_s_per_1000_requests'), why)
                out[f'{k} cgroup CPU s per 1000 driver requests'] = (wd.get('cache_cgroup_cpu_s_per_1000_driver_requests'), why)
                out[f'{k} device writes/s'] = (wd.get('device_writes_per_s'), why)
                if p.get('group_purges'):
                    out[f'{k} group purge ack p99 ms'] = (p['group_purges']['ack'].get('p99_ms'), why)
                    out[f'{k} refill latency p99 ms'] = ((p.get('refills') or {}).get('latency', {}).get('p99_ms'), why)
            else:
                out[f'{k} throughput/s'] = ((p.get('measured') or {}).get('throughput_rps'), why)
                out[f'{k} cache-main CPU s per 1000 requests'] = (wd.get('cache_cpu_s_per_1000_requests'), why)
                out[f'{k} cgroup CPU s per 1000 requests'] = (wd.get('cache_cgroup_cpu_s_per_1000_requests'), why)
                out[f'{k} cgroup CPU s per 1000 driver requests'] = (wd.get('cache_cgroup_cpu_s_per_1000_driver_requests'), why)
        for k, v in (D.get('sweeps') or {}).items():
            out[f'sweep {k} highest clean rate'] = (v.get('highest_clean_rate'), None)
        if 'fill' in D:
            out['fill rate/s'] = (D['fill'].get('rate_per_s'), None)
            out['fill cgroup CPU ms per object'] = (D['fill'].get('cgroup_cpu_ms_per_object'), None)
            out['fill+drain cgroup CPU ms per object'] = (D['fill'].get('cgroup_cpu_ms_per_object_with_drain'), None)
            out['RAM after fill (memory.current median)'] = (((D.get('fill_memory') or {}).get('memory_current') or {}).get('median'), None)
        if S['type'] == 'purge':
            why = None if D.get('valid') else 'purge phase invalid: ' + '; '.join(D.get('invalid_reasons') or [])
            for k in ('ack_seconds', 't50_s', 't95_s', 't100_s', 'refill_rate_per_s', 'cache_cpu_ms_per_refreshed_object',
                      'cache_cgroup_cpu_ms_per_refreshed_object', 'device_bytes_written_per_refreshed_object'):
                if k in D: out[k] = (D[k], why)
            out['p99 until 95% refreshed ms'] = ((D.get('until_95_refreshed') or {}).get('p99_ms'), why)
            out['baseline p99 from schedule ms'] = (((D.get('baseline') or {}).get('from_schedule') or {}).get('p99_ms'), why)
            out['recovered at s'] = ((D.get('recovery') or {}).get('recovered_at_s'), why)
        if S['type'] == 'restart':
            pr = D.get('probe') or {}
            ln = D.get('restore_line') or {}
            af = D.get('after') or {}
            r2 = D.get('second_restart') or {}
            ln2 = r2.get('restore_line') or {}
            for k, v in (('child stop s', D.get('child_stop_s')), ('manager stop s', D.get('manager_stop_s')),
                         ('child started s', D.get('child_started_s')), ('first connection accepted s', pr.get('first_connect_s')),
                         ('first 200 s', pr.get('first_200_s')), ('first 200 from the store s', pr.get('first_hit_200_s')),
                         ('child launch s (stamped)', D.get('child_launch_s')),
                         ('pre-loader hogan_open s (stamped)', D.get('pre_loader_open_s')),
                         ('restore ended (g_loaded=1) s', D.get('restore_ended_s')), ('restore log total s', ln.get('total_s')),
                         ('restore log cap scan s', ln.get('cap_scan_s')), ('restore log loading s', ln.get('loading_s')),
                         ('restore us per object (log)', D.get('restore_us_per_object')),
                         ('restore us per checked object (log)', D.get('restore_us_per_checked_object')),
                         ('tag_history_entries', af.get('tag_history_entries')),
                         ('restore tag_digests_checked', af.get('tag_digests_checked')),
                         ('restore tag_filter_skip_pct', af.get('filter_skip_pct')),
                         ('restore tag_gen_lookup', af.get('tag_gen_lookup')),
                         ('second restart child launch s', r2.get('child_launch_s')),
                         ('second restart pre-loader open s', r2.get('pre_loader_open_s')),
                         ('second restart restore ended s', r2.get('restore_ended_s')),
                         ('second restart log total s', ln2.get('total_s')),
                         ('second restart cap scan s', ln2.get('cap_scan_s')),
                         ('second restart loading s', ln2.get('loading_s')),
                         ('probe refused after start', (pr.get('results_after_start') or {}).get('refused', 0)),
                         ('probe misses until restored', pr.get('misses_until_restored')),
                         ('origin fetches during probe', (D.get('probe_origin') or {}).get('requests')),
                         ('readback covered', (D.get('readback') or {}).get('covered'))):
                if v is not None:
                    out[k] = (v, None)
        if S['type'] == 'cold-purge':
            st = D.get('stages') or {}
            ret = D.get('retention') or {}
            cap = D.get('insert_cap_deltas') or {}
            w1 = D.get('window1_walk_hot') or {}
            w2 = D.get('window2_insert_hot') or {}
            for k, v in (('fill_new rate/s', (D.get('fill_new') or {}).get('rate_per_s')),
                         ('fill_new p99 ms', ((D.get('fill_new') or {}).get('latency') or {}).get('p99_ms')),
                         ('pre_purge memory_current MiB', (st.get('pre_purge') or {}).get('memory_current_mib')),
                         ('post_purge memory_current MiB', (st.get('post_purge') or {}).get('memory_current_mib')),
                         ('post_purge rss MiB', (st.get('post_purge') or {}).get('rss_mib')),
                         ('post_purge pss MiB', (st.get('post_purge') or {}).get('pss_mib')),
                         ('post_purge dir_allocated MiB', (st.get('post_purge') or {}).get('dir_allocated_mib')),
                         ('post_purge g_objects', ((st.get('post_purge') or {}).get('gauges') or {}).get('HOGAN.hogan.g_objects')),
                         ('post_insert memory_current MiB', (st.get('post_insert') or {}).get('memory_current_mib')),
                         ('post_insert rss MiB', (st.get('post_insert') or {}).get('rss_mib')),
                         ('post_insert pss MiB', (st.get('post_insert') or {}).get('pss_mib')),
                         ('post_insert dir_allocated MiB', (st.get('post_insert') or {}).get('dir_allocated_mib')),
                         ('insert c_cap_nuke_objects', cap.get('HOGAN.hogan.c_cap_nuke_objects')),
                         ('insert MAIN.n_lru_nuked', cap.get('MAIN.n_lru_nuked')),
                         ('retain originals hits', (ret.get('originals') or {}).get('hits')),
                         ('retain originals hit_pct', (ret.get('originals') or {}).get('hit_pct')),
                         ('retain new hits', (ret.get('new') or {}).get('hits')),
                         ('retain new hit_pct', (ret.get('new') or {}).get('hit_pct')),
                         ('window1 walk hot post_purge p99 ms', ((w1.get('post_purge_slice') or {}).get('from_schedule') or {}).get('p99_ms')),
                         ('window1 walk hot during_walk p99 ms', ((w1.get('during_walk_slice') or {}).get('from_schedule') or {}).get('p99_ms')),
                         ('window1 walk hot max 1s p99 ms', w1.get('post_purge_max_1s_p99_ms')),
                         ('window1 walk cache cgroup CPU s', (w1.get('post_purge_deltas') or {}).get('cache_cgroup_cpu_seconds')),
                         ('window2 insert hot during_fill p99 ms', ((w2.get('during_fill_new_slice') or {}).get('from_schedule') or {}).get('p99_ms')),
                         ('window2 insert hot cap_evict p99 ms', ((w2.get('during_cap_evict_slice') or {}).get('from_schedule') or {}).get('p99_ms')),
                         ('reaper_wait seconds', (D.get('reaper_wait') or {}).get('seconds')),
                         ('reaper_wait killed_delta', (D.get('reaper_wait') or {}).get('reaper_killed_delta'))):
                if v is not None:
                    out[k] = (v, None)
        if S['type'] == 'reaper-load':
            for k, p in (D.get('phases') or {}).items():
                why = None if p.get('valid') else 'phase invalid: ' + '; '.join(p.get('invalid_reasons') or [])
                wd = p.get('window_deltas') or {}
                cd = wd.get('counter_deltas') or {}
                pm = p.get('phase_meta') or {}
                if p.get('max_1s_p99_ms') is not None:
                    out[f'{k} max 1s p99 ms'] = (p['max_1s_p99_ms'], why)
                if wd.get('cache_cgroup_cpu_seconds') is not None:
                    out[f'{k} cache cgroup CPU s'] = (wd['cache_cgroup_cpu_seconds'], why)
                if wd.get('cgroup_read_bytes') is not None:
                    out[f'{k} cgroup read bytes'] = (wd['cgroup_read_bytes'], why)
                if wd.get('cgroup_written_bytes') is not None:
                    out[f'{k} cgroup written bytes'] = (wd['cgroup_written_bytes'], why)
                if p.get('pre_purge_slice'):
                    out[f'{k} pre_purge p99 ms'] = ((p['pre_purge_slice'].get('from_schedule') or {}).get('p99_ms'), why)
                if p.get('post_purge_slice'):
                    pfs = p['post_purge_slice'].get('from_schedule') or {}
                    out[f'{k} post_purge p50 ms'] = (pfs.get('p50_ms'), why)
                    out[f'{k} post_purge p99 ms'] = (pfs.get('p99_ms'), why)
                    out[f'{k} post_purge p99.9 ms'] = (pfs.get('p999_ms'), why)
                if p.get('post_purge_max_1s_p99_ms') is not None:
                    out[f'{k} post_purge max 1s p99 ms'] = (p['post_purge_max_1s_p99_ms'], why)
                if p.get('during_reaper_slice'):
                    dfs = p['during_reaper_slice'].get('from_schedule') or {}
                    out[f'{k} during_reaper p99 ms'] = (dfs.get('p99_ms'), why)
                    out[f'{k} during_reaper p99.9 ms'] = (dfs.get('p999_ms'), why)
                if p.get('post_purge_deltas'):
                    ppd = p['post_purge_deltas']
                    if ppd.get('cache_cgroup_cpu_seconds') is not None:
                        out[f'{k} post_purge cache cgroup CPU s'] = (ppd['cache_cgroup_cpu_seconds'], why)
                    if ppd.get('cgroup_read_bytes') is not None:
                        out[f'{k} post_purge cgroup read bytes'] = (ppd['cgroup_read_bytes'], why)
                    if ppd.get('cgroup_written_bytes') is not None:
                        out[f'{k} post_purge cgroup written bytes'] = (ppd['cgroup_written_bytes'], why)
                for ck, label_suffix in (('HOGAN.hogan.c_reaper_pass', 'reaper_pass delta'),
                                         ('HOGAN.hogan.c_reaper_killed', 'reaper_killed delta'),
                                         ('HOGAN.hogan.c_reaper_overflow', 'reaper_overflow delta')):
                    if ck in cd:
                        out[f'{k} window {label_suffix}'] = (cd[ck], why)
                for mk in ('reaper_pass_delta', 'reaper_killed_delta', 'reaper_overflow_delta',
                           'in_window_reaper_pass_delta', 'in_window_reaper_killed_delta', 'in_window_reaper_overflow_delta',
                           'total_reaper_pass_delta', 'total_reaper_killed_delta', 'total_reaper_overflow_delta'):
                    if pm.get(mk) is not None:
                        out[f'{k} {mk}'] = (pm[mk], None)
        if S['type'] == 'old-objects':
            syn = D.get('synthetic_purges') or {}
            pp = D.get('post_purges') or {}
            if syn.get('purges_per_s') is not None:
                out['synthetic purges/s'] = (syn['purges_per_s'], None)
            if pp.get('dir_allocated_mib') is not None:
                out['post_purges dir_allocated MiB'] = (pp['dir_allocated_mib'], None)
            for k, p in (D.get('phases') or {}).items():
                tf = p.get('tag_filter') or {}
                if tf.get('skip_pct') is not None:
                    out[f'{k} tag_filter skip_pct'] = (tf['skip_pct'], None)
                    out[f'{k} tag_gen_lookup'] = (tf['gen_lookup'], None)
        return out

def builds(runs_a, runs_b):
    """Per metric: each run's value, the mean per build, B's difference from
    A in percent, and each build's spread among its own runs (100 x
    (max - min) / mean). The difference is a finding only when it is larger
    than both spreads; a gap is left with its reason when a run failed or a
    phase was invalid."""
    def mets(paths):
        out = []
        for p in paths:
            S = load(pathlib.Path(p)/'summary.json')
            out.append((S['run'], S.get('run_ok'), pairs_metrics(S)))
        return out
    A, B = mets(runs_a), mets(runs_b)
    keys = []
    for _, _, m in A+B:
        for k in m:
            if k not in keys: keys.append(k)
    rows = []
    def stats(xs):
        vals = [x for x in xs if isinstance(x, (int, float)) and not isinstance(x, bool)]
        if len(vals) != len(xs) or not vals: return None, None
        mean = sum(vals)/len(vals)
        spread = (100*(max(vals)-min(vals))/mean if mean else None) if len(vals) > 1 else None
        return mean, spread
    for k in keys:
        ra = [m.get(k, (None, 'missing'))[0] for _, _, m in A]; rb = [m.get(k, (None, 'missing'))[0] for _, _, m in B]
        why = sorted({w for _, _, m in A+B for w in [m.get(k, (None, 'missing'))[1]] if w} |
                     {f'run {r} failed' for r, ok, _ in A+B if not ok})
        ma, sa = stats(ra); mb, sb = stats(rb)
        diff = (100*(mb-ma)/ma if ma not in (None, 0) and mb is not None else None)
        bigger = max([x for x in (sa, sb) if x is not None], default=None)
        verdict = None
        if diff is not None and bigger is not None:
            verdict = 'difference' if abs(diff) > bigger else 'indistinguishable'
        rows.append(dict(metric=k, a=ra, b=rb, a_mean=ma, b_mean=mb, diff_pct=diff,
                         a_spread_pct=sa, b_spread_pct=sb, verdict=verdict, gaps=why or None))
    return dict(a=[r for r, _, _ in A], b=[r for r, _, _ in B], rows=rows)

def claims(cal, runs):
    """A rate is claimable only with clean calibration at least 25%
    above it. For each sweep, the highest rate that is valid in the run (with
    every lower rate) and has a valid calibration phase of the same set at
    1.25 times it or more. A closed loop is driver-limited when its
    throughput times 1.25 exceeds the calibration closed loop."""
    C = load(pathlib.Path(cal)/'summary.json')
    cp = C['detail']['phases']
    cal_ok = {s: sorted(p['rate'] for k, p in cp.items() if p.get('kind') == 'paced' and p.get('valid') and p.get('set') == s
                        and re.match(r'(uniform|hot)-\d+$', k)) for s in ('uniform', 'hot')}
    cal_closed = {p['clients']: (p.get('measured') or {}).get('throughput_rps') for k, p in cp.items()
                  if p.get('kind') == 'closed' and not k.startswith('origin') and p.get('valid')}
    out = {}
    for r in runs:
        S = load(pathlib.Path(r)/'summary.json')
        D = S['detail']
        res = {}
        for s, sw in (D.get('sweeps') or {}).items():
            best = None
            for row in sw['rates']:
                if not row['valid']: break
                if any(c >= CLAIM_HEADROOM*row['rate'] for c in cal_ok.get(s, [])): best = row['rate']
            res[s] = dict(highest_clean_rate=sw['highest_clean_rate'], highest_claimable_rate=best)
        for k, p in (D.get('phases') or {}).items():
            if p.get('kind') != 'closed' or k.startswith('origin'): continue
            thr, ref = (p.get('measured') or {}).get('throughput_rps'), cal_closed.get(p['clients'])
            res[k] = dict(throughput_rps=thr, calibration_rps=ref,
                          driver_limited=(None if not thr or not ref else thr*CLAIM_HEADROOM > ref))
        out[S['run']] = res
    return out

if __name__ == '__main__':
    if sys.argv[1] == '--pairs':
        print(json.dumps(pairs(sys.argv[2], sys.argv[3]), indent=1, default=str))
    elif sys.argv[1] == '--compare':
        for p in sys.argv[2:]:
            S = load(pathlib.Path(p)/'summary.json')
            if S: print(table(S))
    elif sys.argv[1] == '--builds':
        i = sys.argv.index('--')
        print(json.dumps(builds(sys.argv[2:i], sys.argv[i+1:]), indent=1, default=str))
    elif sys.argv[1] == '--claims':
        print(json.dumps(claims(sys.argv[2], sys.argv[3:]), indent=1, default=str))
    else:
        analyze(sys.argv[1])
