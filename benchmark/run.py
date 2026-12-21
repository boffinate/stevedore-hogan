#!/usr/bin/env python3
# One run of one configuration. Runs in the load container (--pid=host,
# --cgroupns=host) while vinyld runs alone in the cache container. Starts the
# origin and a one-second sampler, then the run type's steps. Writes
# everything under /out; analyze.py turns that into summary.json. Run types:
# smoke, sizing, reads, purge, calibration, ramcheck, restart, lifecycle, cold-purge, old-objects, reaper-load.
import argparse, concurrent.futures, json, os, pathlib, re, signal, socket, statistics, subprocess, sys, threading, time, traceback, urllib.request

CONFIGS = ('malloc-xkey', 'malloc-cachetag', 'fellow-xkey', 'fellow', 'hogan', 'malloc')
p = argparse.ArgumentParser()
p.add_argument('--config', required=True, choices=CONFIGS)
p.add_argument('--second-restart-objects', type=int, help='restart run: after the read-back, stop cleanly and start once more with objects= set to this (run.sh passes it to the cache), and record that restore')
p.add_argument('--hogan-objects', type=int, help='per-run HOGAN_OBJECTS override (extracted by run.sh and recorded here)')
p.add_argument('--hogan-extra-options', default='', help='per-run comma-separated options appended to HOGAN_OPTIONS (extracted by run.sh and recorded here)')
p.add_argument('--type', required=True, choices=['smoke', 'sizing', 'reads', 'purge', 'calibration', 'ramcheck', 'restart', 'cold-purge', 'old-objects', 'reaper-load', 'lifecycle', 'fill-loss'])
p.add_argument('--url-purge', action='store_true', help='replace each group tag purge with ten native URL purges')
p.add_argument('--body-size', type=int, default=15000, help='body bytes of every object (driver -body-size)')
p.add_argument('--extra-tags', type=int, default=0, help='append this many deterministic multi-scale unpurged tags per object')
p.add_argument('--manager-pid', type=int, required=True, help="host PID of the cache container's first process, cache-entry.sh, which runs the vinyld manager as its child")
p.add_argument('--restart-kill', action='store_true', help='restart run, negative control only: kill the child with SIGKILL instead of stopping it, so the next start must empty the store and the run must fail')
p.add_argument('--restart-synthetic-purges', type=int, default=0, help='restart run: distinct synthetic unrelated purges issued before stop to populate cf_tag_gen')
p.add_argument('--restart-purge-tag', default='', help='restart run: optional coverage tag (e.g. c05) purged without refill before stop')
p.add_argument('--new-objects', type=int, default=400000, help='cold-purge: new keys inserted after the cold purge')
p.add_argument('--cold-wait', type=float, default=65, help='cold-purge: seconds of hot reads after the purge before waiting for walker/drain (covers main\'s 30 s HOGAN_WALK_WAIT plus a full pass)')
p.add_argument('--cold-hot-rate', type=float, default=5000, help='cold-purge: foreground paced hot read rate during purge+walk and insert (0 disables)')
p.add_argument('--old-purges', type=int, default=1100000, help='old-objects: distinct synthetic unrelated purges issued before read phases')
p.add_argument('--old-refill-class', default='c25', help='old-objects: coverage class whose distinct group tags are purged and refilled before synthetic purges')
p.add_argument('--old-refill-groups', type=int, default=2000, help='old-objects: number of groups from --old-refill-class in the Phase C refilled cohort')
p.add_argument('--old-uniform-rates', default='10000,20000,30000', help='old-objects: paced rates for Phase A (>RAM uniform)')
p.add_argument('--old-hot-rates', default='20000,30000', help='old-objects: paced rates for Phases B (hot) and C (refilled)')
p.add_argument('--reaper-load-phases', default='baseline,broad,trickle', help='reaper-load: comma-separated subset of baseline,broad,trickle,overflow')
p.add_argument('--reaper-load-set', default='cohort-groups:c00:10000', help='reaper-load: key set for foreground paced reads (default: 100k >RAM c00 keys untouched by c50, mix, and synthetic purges)')
p.add_argument('--reaper-load-rate', type=float, default=20000, help='reaper-load: foreground paced read rate')
p.add_argument('--reaper-baseline-seconds', type=float, default=30, help='reaper-load: measured duration of the baseline phase')
p.add_argument('--reaper-broad-seconds', type=float, default=35, help='reaper-load: measured duration after the c50 purge in the broad phase')
p.add_argument('--reaper-trickle-seconds', type=float, default=90, help='reaper-load: measured duration of the trickle phase')
p.add_argument('--reaper-overflow-purges', type=int, default=70000, help='reaper-load: distinct synthetic purges issued during the overflow phase')
p.add_argument('--reaper-overflow-seconds', type=float, default=60, help='reaper-load: measured duration after synthetic purges start in the overflow phase')
p.add_argument('--reaper-cooldown-wait', type=float, default=65, help='reaper-load: seconds to wait between active reaper phases so cooldown expires cleanly before the next phase')
p.add_argument('--probe-interval', type=float, default=0.01, help='restart run: seconds between probe requests')
p.add_argument('--probe-timeout', type=float, default=10, help='restart run: connect and response timeout of a probe request')
p.add_argument('--probe-tail', type=float, default=10, help='restart run: seconds the probe goes on after the restore has ended')
p.add_argument('--restart-timeout', type=float, default=3600, help='restart run: longest wait for the restore to end')
p.add_argument('--stop-drain-seconds', type=float, default=300, help='restart run: longest drain before the stop')
p.add_argument('--objects', type=int, default=1000000, help='population; for sizing, the last checkpoint')
p.add_argument('--checkpoints', default='5000,100000,250000,500000,750000,1000000,1250000,1500000,1750000,2000000,3000000,4000000')
p.add_argument('--hot', type=int, default=20000)
p.add_argument('--seed', type=int, default=20261211)
p.add_argument('--fill-workers', type=int, default=64)
p.add_argument('--fill-rate', type=float, default=0, help='fills started per second in every fill; 0 fills as fast as --fill-workers clients go')
p.add_argument('--count-failed-fetches', action='store_true', help='fill-loss: a fill request that fails (transport error, cut-off response or a status other than 200) is counted and reported instead of failing the run; for a cache whose RAM is smaller than the bodies in transfer')
p.add_argument('--read-workers', type=int, default=256, help='paced read workers at start, each with its own keep-alive connection; the driver adds workers while all are busy')
p.add_argument('--read-grow-max', type=int, default=8192, help='maximum additional paced read workers; 0 keeps response buffers bounded for large bodies')
p.add_argument('--verify-workers', type=int, default=64, help='workers for read-back probes and hot-set warm-up')
p.add_argument('--side-workers', type=int, default=64)
p.add_argument('--refill-workers', type=int, default=64)
p.add_argument('--closed-clients', type=int, default=64)
p.add_argument('--rates', default='1000,5000,10000,20000,30000')
p.add_argument('--settle', type=float, default=10)
p.add_argument('--sweep-seconds', type=float, default=30)
p.add_argument('--hot-rate', type=float, default=5000)
p.add_argument('--mix-seconds', type=float, default=60)
p.add_argument('--mix-rates', default='5,50', help='group purges per second in the two replacement mixes')
p.add_argument('--closed-seconds', type=float, default=30)
p.add_argument('--coverage', default='c50', help='purge run: coverage tag purged')
p.add_argument('--baseline-seconds', type=float, default=20)
p.add_argument('--after-seconds', type=float, default=180)
p.add_argument('--drain-seconds', type=float, default=60)
p.add_argument('--probe-keys', type=int, default=1000, help='seeded old and new keys each, read after each checkpoint')
p.add_argument('--collateral-keys', type=int, default=20000, help='purge run: unaffected keys read back after the purge')
p.add_argument('--purge-timeout', default='600s')
p.add_argument('--guard-mem-gib', type=float, default=4)
p.add_argument('--guard-disk-gib', type=float, default=50)
p.add_argument('--guard-factor', type=float, default=1.25)
p.add_argument('--initial-slope-ram', type=float, help='bytes of cache RAM per object assumed until measured [max(17000, body-size+2000) for malloc, 4096 otherwise]')
p.add_argument('--initial-slope-disk', type=float, help='bytes of store per object assumed likewise [0 for malloc, max(32768, body-size+4096) otherwise]')
p.add_argument('--origin-rates', default='10000,20000,30000,40000', help='calibration: paced rates sent straight to the origin')
p.add_argument('--ramcheck-groups', type=int, default=10, help='ramcheck: groups of the oldest ids purged')
p.add_argument('--vsc-every', type=int, default=5, help='full counter set every n-th sample; the main, engine and xkey counters every second')
p.add_argument('--http-port', type=int, default=29180)
p.add_argument('--origin-port', type=int, default=29181)
p.add_argument('--control-port', type=int, default=29182)
p.add_argument('--cli-port', type=int, default=27182)
p.add_argument('--race-driver', action='store_true', help='check runs only: use the race-detector build of the driver for every step')
p.add_argument('--store-dev', help='block device holding the store, as named in /proc/diskstats [found from /store]')
p.add_argument('--store-disk-majmin', help='major:minor of the whole disk holding the store, as named in io.stat [found from /store]')
a = p.parse_args()
if a.type == 'restart' and a.config != 'hogan':
    p.error('restart runs measure Hogan\'s restore; use --config hogan')
if a.type == 'fill-loss' and a.config != 'hogan':
    p.error('fill-loss runs read Hogan\'s counters; use --config hogan')
if a.count_failed_fetches and a.type != 'fill-loss':
    p.error('--count-failed-fetches applies to --type fill-loss')
if a.read_grow_max < 0 or a.read_workers < 1 or a.verify_workers < 1:
    p.error('read and verification workers must be positive; --read-grow-max must be nonnegative')
if a.second_restart_objects and a.type != 'restart':
    p.error('--second-restart-objects belongs to restart runs')
if a.restart_purge_tag and a.restart_purge_tag not in ('c00', 'c05', 'c10', 'c25', 'c50'):
    p.error('--restart-purge-tag must be one of c00, c05, c10, c25, c50')
if a.type == 'reaper-load':
    bad_phases = [x.strip() for x in a.reaper_load_phases.split(',') if x.strip() and x.strip() not in ('baseline', 'broad', 'trickle', 'overflow')]
    if bad_phases:
        p.error(f'--reaper-load-phases contains unknown phase(s): {", ".join(bad_phases)}')

R = pathlib.Path('/out')
RAW = R/'raw'
DRV = '/opt/bin/driver-race' if a.race_driver else '/opt/bin/driver'
CACHE = f'127.0.0.1:{a.http_port}'
ORIGIN = f'127.0.0.1:{a.origin_port}'
CONTROL = f'http://127.0.0.1:{a.control_port}'
VSM = '/vsm/home'
os.environ['PATH'] = '/opt/vinyl/bin:/opt/vinyl/sbin:' + os.environ['PATH']
os.environ['LD_LIBRARY_PATH'] = '/opt/vinyl/lib'
CLK = os.sysconf('SC_CLK_TCK')
PAGE = os.sysconf('SC_PAGE_SIZE')
GIB = 1 << 30
XKEY = a.config in ('malloc-xkey', 'fellow-xkey')
HOGAN = a.config == 'hogan'
FELLOW = a.config in ('fellow-xkey', 'fellow')
MALLOC = a.config in ('malloc-xkey', 'malloc-cachetag', 'malloc')
CACHETAG = a.config == 'malloc-cachetag'
TAGS = a.config not in ('malloc', 'fellow')
if a.url_purge and a.type != 'reads': p.error('--url-purge requires --type reads')
if not TAGS and a.type in ('purge', 'ramcheck'): p.error('this configuration has no tag invalidation')
# Body bytes dominate large-object fills; estimates based only on the main
# 15 KB workload would let the preflight admit a cache larger than host RAM.
if a.initial_slope_ram is None: a.initial_slope_ram = max(17000, a.body_size + 2000) if MALLOC else 4096
if a.initial_slope_disk is None: a.initial_slope_disk = 0 if MALLOC else max(32768, a.body_size + 4096)
POP = max(int(x) for x in a.checkpoints.split(',')) if a.type == 'sizing' else (a.objects + a.new_objects if a.type == 'cold-purge' else a.objects)
HOT_LIMIT = a.objects if a.type == 'cold-purge' else 0
phase = 'startup'
quiet_window = None  # (start, measure_from, end) for non-purge paced/closed windows
stop = threading.Event()
sampler_errors = []
failures = []
notes = []
drain_timeouts = []
origin = None
CG = None
LOADCG = None
MGR = None  # host PID of the running vinyld manager; changes at a restart
restarting = threading.Event()  # set while vinyld is down or starting
restart_sampler_errors = []

def log(*x):
    print(time.strftime('%H:%M:%S'), *x, flush=True)

def wjson(name, obj):
    (R/name).write_text(json.dumps(obj, indent=1, default=str))

def rjson(name):
    try: return json.loads((R/name).read_text())
    except Exception: return None

def fail(step, kind, **kw):
    failures.append(dict(step=step, kind=kind, **kw))
    log('FAIL', step, kind, kw)

# ---------------------------------------------------------------- probes

def stat_fields(pid):
    raw = pathlib.Path(f'/proc/{pid}/stat').read_text()
    return raw[raw.rfind(')')+2:].split()

def children(pid):
    return [int(k) for k in pathlib.Path(f'/proc/{pid}/task/{pid}/children').read_text().split()]

def find_manager():
    """The vinyld manager: the vinyld child of cache-entry.sh, the
    container's first process."""
    p = a.manager_pid
    if os.path.basename(os.readlink(f'/proc/{p}/exe')) == 'vinyld':
        return p
    for k in children(p):
        try:
            if os.path.basename(os.readlink(f'/proc/{k}/exe')) == 'vinyld':
                return k
        except OSError:
            pass
    raise RuntimeError('no vinyld under the container process %d' % p)

def wait_manager(timeout=30, other_than=None):
    t0 = time.time()
    while True:
        try:
            m = find_manager()
            if m != other_than: return m
        except (OSError, RuntimeError):
            if time.time()-t0 > timeout: raise
        if time.time()-t0 > timeout: raise RuntimeError('no new vinyld manager')
        time.sleep(.002)

def cache_main():
    for k in children(MGR):
        try:
            if pathlib.Path(f'/proc/{k}/comm').read_text().strip() == 'cache-main':
                return k
        except OSError:
            pass
    raise RuntimeError('cache-main not found under manager %d' % MGR)

def cgroup_dir(pid):
    for line in pathlib.Path(f'/proc/{pid}/cgroup').read_text().splitlines():
        if line.startswith('0::'):
            return pathlib.Path('/sys/fs/cgroup' + line[3:])
    raise RuntimeError('no cgroup v2 path')

def kv(text):
    out = {}
    for line in text.splitlines():
        q = line.split()
        if len(q) == 2 and q[1].lstrip('-').isdigit():
            out[q[0]] = int(q[1])
    return out

# memory.peak is a lifetime high-water mark, so it is never read: memory is
# memory.current and memory.stat at the moment of the sample.
def cgroup(cg):
    m = kv((cg/'memory.stat').read_text())
    cur = int((cg/'memory.current').read_text())
    io = {}
    for line in (cg/'io.stat').read_text().splitlines() if (cg/'io.stat').exists() else []:
        dev, *f = line.split()
        io[dev] = {k: int(v) for k, v in (x.split('=') for x in f)}
    return dict(memory_current=cur, without_file=cur-m.get('active_file', 0)-m.get('inactive_file', 0),
                memory_stat=m, cpu_stat=kv((cg/'cpu.stat').read_text()), io_stat=io,
                memory_events=kv((cg/'memory.events').read_text()) if (cg/'memory.events').exists() else None)

def proc(pid):
    f = stat_fields(pid)
    st = pathlib.Path(f'/proc/{pid}/status').read_text()
    vm = {l.split(':')[0]: int(l.split()[1])*1024 for l in st.splitlines() if l.startswith(('VmRSS', 'RssAnon', 'RssFile', 'RssShmem'))}
    return dict(pid=pid, comm=pathlib.Path(f'/proc/{pid}/comm').read_text().strip(), exe=os.readlink(f'/proc/{pid}/exe'),
                start_ticks=int(f[19]), user_s=int(f[11])/CLK, sys_s=int(f[12])/CLK, threads=int(f[17]),
                rss_bytes=int(pathlib.Path(f'/proc/{pid}/statm').read_text().split()[1])*PAGE, status=vm)

def rollup(pid):
    return kv('\n'.join(l.replace(':', '').replace(' kB', '') for l in pathlib.Path(f'/proc/{pid}/smaps_rollup').read_text().splitlines()[1:]))

def meminfo():
    m = {}
    for line in pathlib.Path('/proc/meminfo').read_text().splitlines():
        k, v = line.split(':', 1)
        if k in ('MemTotal', 'MemFree', 'MemAvailable', 'Cached', 'SwapTotal', 'SwapFree', 'Dirty', 'Writeback'):
            m[k] = int(v.split()[0])*1024
    return m

def disk_free():
    s = os.statvfs('/store')
    return s.f_bavail*s.f_frsize

KEEP = ('MAIN.', 'HOGAN.', 'FELLOW.', 'SLASH.', 'XKEY.', 'CACHETAG.', 'SMA.', 'BUDDY.')
def vstat(full=True, timeout=30):
    out = subprocess.run(['vinylstat', '-n', VSM, '-1', '-j'], capture_output=True, text=True, timeout=timeout)
    if out.returncode != 0:
        raise RuntimeError('vinylstat failed: '+out.stderr[:200])
    j = json.loads(out.stdout)
    c = j.get('counters', j)
    return {k: v['value'] for k, v in c.items() if isinstance(v, dict) and 'value' in v and (full or k.startswith(KEEP))}

def kind_of(path):
    n = path.name
    if n.endswith('.stv'): return 'fellow-store'
    if n.endswith('.sst'): return 'sst'
    if n.endswith('.blob'): return 'blob'
    if n.endswith('.log') and n[:-4].isdigit(): return 'wal'
    if n.startswith('MANIFEST') or n.startswith('OPTIONS') or n == 'CURRENT': return 'manifest'
    return 'other'

def dirbytes():
    kinds = {}
    for root, _, files in os.walk('/store'):
        for n in files:
            pth = pathlib.Path(root)/n
            try: s = pth.stat()
            except OSError: continue
            k = kinds.setdefault(kind_of(pth), dict(files=0, apparent=0, allocated=0))
            k['files'] += 1; k['apparent'] += s.st_size; k['allocated'] += s.st_blocks*512
    tot = dict(apparent=sum(k['apparent'] for k in kinds.values()), allocated=sum(k['allocated'] for k in kinds.values()))
    return dict(total=tot, kinds=kinds)

def diskstats():
    out = {}
    for line in pathlib.Path('/proc/diskstats').read_text().splitlines():
        f = line.split()
        if re.match(r'(loop|ram|zram)', f[2]): continue
        out[f[2]] = dict(reads=int(f[3]), read_sectors=int(f[5]), writes=int(f[7]), written_sectors=int(f[9]))
    return out

def ctl(path, post=False):
    req = urllib.request.Request(CONTROL+path, method='POST' if post else 'GET')
    return urllib.request.urlopen(req, timeout=60).read().decode()

def fetchstats():
    return json.loads(ctl('/fetchstats'))

def capture(name=None, vsc=True, full=True, with_rollup=True, with_dir=True):
    pid = cache_main()
    d = dict(time=time.time(), phase=phase, cache=proc(pid), manager=proc(MGR), cgroup=cgroup(CG),
             load_cgroup_cpu=kv((LOADCG/'cpu.stat').read_text()), host=meminfo(), disk_free=disk_free(),
             origin=proc(origin.pid) if origin else None, diskstats=diskstats())
    if with_dir:
        d['dir'] = dirbytes()
    if with_rollup:
        try: d['rollup'] = rollup(pid)
        except OSError as e: d['rollup_error'] = str(e)
    if vsc:
        d['vsc'] = vstat(full)
    if name:
        wjson(name+'.json', d)
    return d

def sampler():
    n = 0
    with (R/'samples.jsonl').open('w') as f:
        while not stop.is_set():
            at = time.monotonic()
            try:
                qw = quiet_window
                now = time.time()
                in_run = qw is not None and qw[0] <= now < qw[2]
                in_measure = qw is not None and qw[1] <= now < qw[2]
                # smaps_rollup walks the page tables under the mmap lock, so
                # the sampler leaves it to the boundary captures. During
                # non-purge paced/closed phases, also skip walking /store
                # (which can hold thousands of RocksDB files) and spawning
                # vinylstat inside the measured interval so the sampler does
                # not preempt the load generator on their shared CPUs.
                d = capture(vsc=not in_measure, full=(n % a.vsc_every == 0), with_rollup=False, with_dir=not in_run)
                f.write(json.dumps(d, default=str)+'\n'); f.flush()
            except Exception as e:
                if restarting.is_set():
                    # The cache is down or starting: keep what the cgroup and
                    # the host can say. Such samples have no counters, so no
                    # window is measured across them.
                    restart_sampler_errors.append(dict(time=time.time(), phase=phase, error=repr(e)))
                    try:
                        d = dict(time=time.time(), phase=phase, restarting=True, cgroup=cgroup(CG), host=meminfo(),
                                 dir=dirbytes(), diskstats=diskstats(), load_cgroup_cpu=kv((LOADCG/'cpu.stat').read_text()))
                        f.write(json.dumps(d, default=str)+'\n'); f.flush()
                    except Exception as e2:
                        restart_sampler_errors.append(dict(time=time.time(), phase=phase, error=repr(e2)))
                else:
                    sampler_errors.append(dict(time=time.time(), phase=phase, error=repr(e)))
            n += 1
            stop.wait(max(0, 1-(time.monotonic()-at)))

# ---------------------------------------------------------------- driver

def drv_cmd(label, action, opts):
    cmd = [DRV, '-action', action, '-cache', opts.pop('cache', CACHE), '-control', CONTROL[7:], '-population', str(POP),
           '-seed', str(a.seed), '-hot', str(a.hot), '-label', label, '-purge-timeout', a.purge_timeout, '-body-size', str(a.body_size),
           '-out', str(RAW/f'{label}.bin')]
    if HOT_LIMIT > 0: cmd += ['-hot-limit', str(HOT_LIMIT)]
    if a.extra_tags > 0: cmd += ['-extra-tags', str(a.extra_tags)]
    if XKEY and not a.url_purge: cmd.append('-expect-purged')
    if a.url_purge: cmd.append('-url-purge')
    for k, v in opts.items():
        if v is True: cmd.append('-'+k.replace('_', '-'))
        elif v is not None and v is not False: cmd += ['-'+k.replace('_', '-'), str(v)]
    return cmd

def drv(label, action, expect_fail=False, **opts):
    global phase
    phase = label
    cmd = drv_cmd(label, action, opts)
    (R/f'{label}.command.json').write_text(json.dumps(cmd))
    t0 = time.time()
    with (R/f'{label}.summary.json').open('w') as out, (R/f'{label}.stderr').open('w') as err:
        rc = subprocess.run(cmd, stdout=out, stderr=err).returncode
    s = rjson(f'{label}.summary.json') or {}
    s.update(exit=rc, wall_seconds=time.time()-t0, started=t0)
    wjson(f'{label}.summary.json', s)
    log(label, 'exit', rc, 'ok', s.get('ok'), 'errors', s.get('errors'), 'stale', s.get('stale'), 'purge_failures', s.get('purge_failures'))
    if rc != 0 and not expect_fail:
        fail(label, 'driver', exit=rc, errors=s.get('errors'), stale=s.get('stale'), leaks=s.get('xkey_leaks'),
             purge_failures=s.get('purge_failures'), bad_bodies=s.get('bad_bodies'))
    return s

def drv_async(label, action, **opts):
    cmd = drv_cmd(label, action, opts)
    (R/f'{label}.command.json').write_text(json.dumps(cmd))
    return subprocess.Popen(cmd, stdout=(R/f'{label}.summary.json').open('w'), stderr=(R/f'{label}.stderr').open('w')), time.time()

def drv_wait(label, pr):
    pr, t0 = pr
    rc = pr.wait()
    s = rjson(f'{label}.summary.json') or {}
    s.update(exit=rc, wall_seconds=time.time()-t0, started=t0)
    wjson(f'{label}.summary.json', s)
    log(label, 'exit', rc, 'ok', s.get('ok'), 'errors', s.get('errors'), 'stale', s.get('stale'), 'missed', s.get('missed'), 'late', s.get('late'))
    if rc != 0:
        fail(label, 'driver', exit=rc, errors=s.get('errors'), stale=s.get('stale'), leaks=s.get('xkey_leaks'),
             purge_failures=s.get('purge_failures'), bad_bodies=s.get('bad_bodies'))
    return s

def forbid(on):
    ctl('/forbid?on=' + ('1' if on else '0'), post=True)

def read_hits(label, spec, workers=None, bitmap=False):
    """Reads keys that must all be cached: the origin refuses every fetch."""
    f0 = fetchstats()['forbidden']
    forbid(True)
    try:
        s = drv(label, 'read', set=spec, workers=a.verify_workers if workers is None else workers, bitmap=(str(R/f'{label}.bitmap') if bitmap else None))
    finally:
        forbid(False)
    s['origin_fetches_refused'] = fetchstats()['forbidden']-f0
    wjson(f'{label}.summary.json', s)
    if s['origin_fetches_refused'] or s.get('covered') != s.get('ids'):
        fail(label, 'not-retained', refused=s['origin_fetches_refused'], covered=s.get('covered'), ids=s.get('ids'))
    return s

def probe_retention(label, spec, workers=64):
    """Reads keys with origin fetches forbidden, counting 200 hits vs 503
    misses without failing on 503. Asserts every 503 miss came from an actual
    origin-forbidden fetch so internal errors cannot masquerade as misses."""
    f0 = fetchstats()['forbidden']
    forbid(True)
    try:
        s = drv(label, 'probe-retention', set=spec, workers=workers)
    finally:
        forbid(False)
    refused = fetchstats()['forbidden']-f0
    s['origin_fetches_refused'] = refused
    wjson(f'{label}.summary.json', s)
    hits, misses, ids = s.get('hits', 0), s.get('misses', 0), s.get('ids', 0)
    if misses != refused or hits + misses != ids:
        fail(label, 'retention-503-mismatch', hits=hits, misses=misses, refused=refused, ids=ids)
    return s

# ---------------------------------------------------------------- engine state

def engine_busy(v):
    """Work the engine still has in hand: Vinyl's expiry mailbox; Hogan's
    write queue, pending tag work and pending nukes;
    Fellow's disk LRU work."""
    busy = []
    if v.get('MAIN.exp_mailed') != v.get('MAIN.exp_received'): busy.append('expiry mailbox')
    if HOGAN:
        for k in ('g_queue_items', 'g_tag_pending_bytes', 'g_tag_purge_jobs', 'g_nuked_pending'):
            if v.get(f'HOGAN.hogan.{k}'): busy.append(k)
    if FELLOW:
        for k in ('g_dsk_lru_waiting', 'g_dsk_lru_freeing', 'g_dsk_lru_deficit'):
            if v.get(f'FELLOW.fellow.{k}'): busy.append(k)
    return busy

def drain(label, seconds=None, fixed=False):
    """Waits until the engine has no work in hand and the object counts have
    stopped moving for two consecutive seconds, for at most `seconds`; with
    fixed, always the whole time, and then quiet must hold at the end. A
    drain that ends busy is recorded in the result as a drain timeout."""
    global phase
    phase = label
    seconds = a.drain_seconds if seconds is None else seconds
    t0 = time.time(); last = None; stable = 0; v = {}; first_quiet = None
    while True:
        v = vstat(False)
        busy = engine_busy(v)
        # Idle worker threads each reserve an objcore; reaping those threads
        # must not masquerade as engine work after all objects are saved.
        def live_counts(stats):
            return (stats.get('MAIN.n_objectcore', 0)-stats.get('MAIN.threads', 0),
                    stats.get('MAIN.n_object'), stats.get('MAIN.busy_wakeup'), stats.get('MAIN.backend_req'))
        same = last is not None and live_counts(last) == live_counts(v)
        stable = stable+1 if (not busy and same) else 0
        last = v
        if stable >= 2 and first_quiet is None:
            first_quiet = time.time()-t0
        if stable >= 2 and not fixed: break
        if time.time()-t0 >= seconds: break
        time.sleep(1)
    res = dict(seconds=time.time()-t0, limit=seconds, first_quiet_after=first_quiet, drained=stable >= 2, busy=engine_busy(v),
               queue_items=v.get('HOGAN.hogan.g_queue_items'))
    wjson(f'{label}.drain.json', res)
    if not res['drained']:
        drain_timeouts.append(dict(step=label, seconds=round(res['seconds'], 1), busy=res['busy']))
        log('drain timeout', label, res['busy'])
    return res

def wait_rocksdb_idle(label, seconds=180):
    """Waits until RocksDB background flushes and compactions (and engine_busy)
    stay zero for three consecutive seconds, so residual L0 SSTs do not skew
    subsequent reads or restarts."""
    global phase
    phase = label
    t0 = time.time(); quiet = 0; v = {}
    while True:
        v = vstat(False)
        busy = engine_busy(v)
        if HOGAN:
            for k in ('g_rocksdb_flushes', 'g_rocksdb_compactions'):
                if v.get(f'HOGAN.hogan.{k}'): busy.append(k)
        quiet = quiet + 1 if not busy else 0
        if quiet >= 3: break
        if time.time() - t0 >= seconds: break
        time.sleep(1)
    res = dict(seconds=round(time.time()-t0, 2), limit=seconds, idle=quiet >= 3,
               flushes=v.get('HOGAN.hogan.g_rocksdb_flushes'), compactions=v.get('HOGAN.hogan.g_rocksdb_compactions'),
               pending_bytes=v.get('HOGAN.hogan.g_rocksdb_pending_bytes'))
    wjson(f'{label}.rocksdb.json', res)
    if not res['idle']:
        notes.append(dict(step=label, note='rocksdb background work did not go idle within limit', **res))
        log('rocksdb wait timeout', label, res)
    return res

def ten(label):
    """Waits 5 s, then ten captures one second apart: median and range."""
    global phase
    phase = label
    time.sleep(5)
    caps = []
    for i in range(10):
        t = time.time()
        caps.append(capture())
        time.sleep(max(0, 1-(time.time()-t)))
    def stat(f):
        x = [f(c) for c in caps]
        return dict(median=statistics.median(x), min=min(x), max=max(x))
    out = dict(memory_current=stat(lambda c: c['cgroup']['memory_current']),
               without_file=stat(lambda c: c['cgroup']['without_file']),
               rss=stat(lambda c: c['cache']['rss_bytes']),
               pss=stat(lambda c: c.get('rollup', {}).get('Pss', 0)*1024),
               anon=stat(lambda c: c['cgroup']['memory_stat'].get('anon', 0)),
               file=stat(lambda c: c['cgroup']['memory_stat'].get('file', 0)),
               dir_allocated=stat(lambda c: c['dir']['total']['allocated']),
               dir_apparent=stat(lambda c: c['dir']['total']['apparent']),
               mem_available=stat(lambda c: c['host']['MemAvailable']),
               pids=sorted({(c['cache']['pid'], c['cache']['start_ticks'], c['cache']['exe']) for c in caps}))
    wjson(f'{label}.ten.json', dict(summary=out, captures=caps))
    return out, caps[-1]

def peak_between(t0, t1):
    pk = dict(memory_current=0, without_file=0, rss=0, dir_allocated=0, min_mem_available=None)
    with (R/'samples.jsonl').open() as f:
        for line in f:
            try: d = json.loads(line)
            except ValueError: continue
            if not (t0-1.5 <= d['time'] <= t1+1.5): continue
            pk['memory_current'] = max(pk['memory_current'], d['cgroup']['memory_current'])
            pk['without_file'] = max(pk['without_file'], d['cgroup']['without_file'])
            pk['rss'] = max(pk['rss'], d['cache']['rss_bytes'])
            if d.get('dir'):
                pk['dir_allocated'] = max(pk['dir_allocated'], d['dir']['total']['allocated'])
            m = d['host']['MemAvailable']
            pk['min_mem_available'] = m if pk['min_mem_available'] is None else min(pk['min_mem_available'], m)
    return pk

# Hogan counters that a healthy run leaves at zero. The first list is faults:
# a store or harness error in any run. The second is an object that was
# fetched and served but not kept, or kept only for a moment: zero in every
# run that must keep what it filled, and the measurement of a fill-loss run.
HOGAN_FAULTS = ('c_write_fail', 'c_tag_reject', 'c_rocksdb_bg_errors', 'c_body_read_fail', 'c_reload_fail', 'c_ban_fail',
                'c_tag_purge_fail', 'c_tag_stale_read_fail', 'c_tag_stale_bad_record', 'g_write_failing')
HOGAN_NOT_KEPT = ('c_persist_fail', 'c_queue_full', 'c_cap_nuke_objects', 'c_cap_nuke_disk', 'c_cap_nuke_stuck', 'c_disk_full', 'c_too_big',
                  'c_unsaved_kept', 'c_unsaved_evict', 'c_unsaved_transient', 'c_unsaved_dropped', 'c_unsaved_fail', 'c_fail',
                  'c_late_disk_full', 'c_late_too_big')

def inventory(label, n, v):
    """After a fill: N unique fills, N origin fetches, matching objcores, and
    no expiry, eviction, save failure or transient fallback."""
    fs = fetchstats()
    checks = dict(origin_total=(fs['total'], n), origin_distinct=(fs['distinct'], n), origin_multi=(fs['multi'], 0),
                  n_objectcore=(v.get('MAIN.n_objectcore'), n), n_expired=(v.get('MAIN.n_expired'), 0),
                  n_lru_nuked=(v.get('MAIN.n_lru_nuked'), 0))
    if HOGAN:
        h = lambda k: v.get(f'HOGAN.hogan.{k}')
        checks.update(hogan_objects=(h('g_objects'), n))
        for k in HOGAN_FAULTS + HOGAN_NOT_KEPT:
            # The waiting build exposes c_queue_wait instead of c_queue_full.
            if k == 'c_queue_full' and h(k) is None:
                continue
            checks[k] = (h(k), 0)
    if CACHETAG:
        # Publish an exact namespace snapshot outside the measured window;
        # normal background publication can lag a mutating request.
        urllib.request.urlopen(f'http://{CACHE}/__cachetag_sync', timeout=10).close()
        cv = vstat(False)
        def total(suffix):
            values = [value for key, value in cv.items() if key.startswith('CACHETAG.') and key.endswith('.'+suffix)]
            return sum(values) if values else None
        checks['cachetag_objects'] = (total('volatile_objects'), n)
        for k in ('limit_rejections', 'persist_failures'):
            checks['cachetag_'+k] = (total(k), 0)
    if FELLOW:
        for k in ('c_allocobj_fail', 'c_mem_obj_fail', 'c_dsk_obj_get_fail'):
            checks[k] = (v.get(f'FELLOW.fellow.{k}'), 0)
    for k in sorted(x for x in v if x.startswith('SMA.') and x.endswith('.c_fail')):
        checks[k] = (v[k], 0)
    # Refused fetches in reads that must hit are counted by the origin and
    # fail their step; any other failed fetch is a store or harness fault.
    checks['fetch_failed'] = (v.get('MAIN.fetch_failed'), fs['forbidden'])
    if XKEY:
        groups = len({i // 10 for i in range(n)})
        classes = len({c for c in classes_present(n)})
        scales = (1, 1, 10, 10, 100, 100, 1000, 1000)
        extra = sum(len({i // (scales[e] if e < len(scales) else 1000) for i in range(n)}) for e in range(a.extra_tags))
        checks['xkey_keys'] = (v.get('XKEY.g_keys'), n + groups + classes + 1 + extra)
    bad = {k: x for k, x in checks.items() if x[0] != x[1]}
    # Each worker thread keeps one objcore and one objhead allocated ahead of
    # its next lookup, and MAIN.n_objectcore counts them, so after hits the
    # gauge can exceed N by up to the number of worker threads.
    oc, thr = v.get('MAIN.n_objectcore'), v.get('MAIN.threads') or 0
    if 'n_objectcore' in bad and oc is not None and n <= oc <= n + thr:
        del bad['n_objectcore']
        checks['n_objectcore'] = (oc, f'{n}..{n + thr}')
    res = dict(n=n, ok=not bad, checks=checks, bad=bad, fetchstats=fs,
               storage={k: x for k, x in v.items() if k.startswith(('HOGAN.', 'FELLOW.', 'SLASH.', 'BUDDY.', 'XKEY.', 'CACHETAG.', 'SMA.'))})
    wjson(f'{label}.inventory.json', res)
    return res

LAYOUT = None
def classes_present(n):
    # Coverage classes among the first n ids, from the driver's layout.
    return [c for c, first in LAYOUT['first_id_by_class'].items() if first is not None and first < n]

# ---------------------------------------------------------------- steps

def fill(label, to, frm, count_failed=False):
    t0 = time.time()
    s = drv(label, 'fill', **{'from': frm, 'to': to, 'workers': a.fill_workers, 'fill_rate': a.fill_rate or None, 'fill_count_failed': count_failed,
                               'guard_mem_gib': a.guard_mem_gib, 'guard_disk_gib': a.guard_disk_gib})
    t1 = time.time()
    end = capture(label+'-end', vsc=False, with_rollup=False)
    pk = peak_between(t0, t1)
    for k, x in (('memory_current', end['cgroup']['memory_current']), ('without_file', end['cgroup']['without_file']),
                 ('rss', end['cache']['rss_bytes']), ('dir_allocated', end['dir']['total']['allocated'])):
        pk[k] = max(pk[k], x)
    m = end['host']['MemAvailable']
    pk['min_mem_available'] = m if pk['min_mem_available'] is None else min(pk['min_mem_available'], m)
    s['peak'] = pk
    s['rate_per_s'] = s.get('issued', 0)/s['elapsed_seconds'] if s.get('elapsed_seconds') else None
    wjson(f'{label}.summary.json', s)
    return s

def headroom(n_from, n_to, slope_ram, slope_disk):
    m, d = meminfo()['MemAvailable'], disk_free()
    need_ram = a.guard_factor*(n_to-n_from)*slope_ram
    need_disk = a.guard_factor*(n_to-n_from)*slope_disk
    ok = m-need_ram >= a.guard_mem_gib*GIB and d-need_disk >= a.guard_disk_gib*GIB
    return dict(ok=ok, mem_available=m, disk_free=d, projected_ram=need_ram, projected_disk=need_disk,
                slope_ram=slope_ram, slope_disk=slope_disk, factor=a.guard_factor)

def checkpoint(label, n, prev, fill_label):
    """Drain for the full 60 s, ten samples, inventory, then the seeded probe
    of old and new keys with origin fetches refused."""
    dr = drain(label+'-drain', fixed=True)
    tn, last = ten(label)
    inv = inventory(label, n, last['vsc'])
    if not inv['ok']:
        fail(label, 'inventory', bad=inv['bad'])
    pr = {}
    if prev > 0:
        pr['old'] = read_hits(label+'-probe-old', f'sample:0:{prev}:{a.probe_keys}')
    pr['new'] = read_hits(label+'-probe-new', f'sample:{prev}:{n}:{a.probe_keys}')
    probe_ok = all(x.get('covered') == x.get('ids') and not x.get('origin_fetches_refused') and x.get('exit') == 0 for x in pr.values())
    res = dict(n=n, fill_label=fill_label, drain=dr, ten=tn, inventory_ok=inv['ok'], probe_ok=probe_ok,
               probe={k: dict(ids=x.get('ids'), covered=x.get('covered'), refused=x.get('origin_fetches_refused')) for k, x in pr.items()})
    wjson(f'{label}.checkpoint.json', res)
    return res

def warm_hot(label):
    return read_hits(label, 'hot')

def warm_cohort(label, spec):
    """Two passes with a drain between them: pass 1 reloads cold HO_F_STUB
    objects into RAM (where the request-local memo skips attaching res->digests
    in vcl_deliver); draining lets hogan_reclaim() finish any HA_FORCE overshoot
    evictions before pass 2 attaches res->digests to every resident object."""
    s1 = read_hits(label+'-1', spec, workers=64)
    drain(label+'-drain1', seconds=10)
    s2 = read_hits(label+'-2', spec, workers=64)
    drain(label+'-drain2', seconds=10)
    return s1, s2

def expect_no_stale_reads(label, s=None):
    """Verify zero cf_fixed reads occurred during the measured window of a
    RAM-resident phase (recording any settle-window attaches as a note)."""
    if not HOGAN: return
    w = (s or {}).get('window') or {}
    mf, en = w.get('measure_from'), w.get('end')
    if mf and en and (R/'samples.jsonl').exists():
        # Wait up to 2 s for the 1 Hz sampler to record a sample at or after `en`.
        pre_s, post_s = None, None
        for _ in range(3):
            pre_s, post_s = None, None
            for line in (R/'samples.jsonl').open():
                try: d = json.loads(line)
                except ValueError: continue
                if not d.get('vsc'): continue
                if d['time'] <= mf: pre_s = d
                if d['time'] >= en and post_s is None: post_s = d
            if post_s is not None: break
            time.sleep(1.0)
        if pre_s and post_s:
            v0, v1 = pre_s['vsc'], post_s['vsc']
            if 'HOGAN.hogan.c_tag_stale_read' in v0 and 'HOGAN.hogan.c_tag_stale_read' in v1:
                dm = v1['HOGAN.hogan.c_tag_stale_read'] - v0['HOGAN.hogan.c_tag_stale_read']
                if dm != 0:
                    fail(label, 'unexpected-cf-fixed-reads', measured_delta=dm)
                pre = rjson(label+'-pre.json') or {}
                post = rjson(label+'-post.json') or {}
                pv0, pv1 = (pre.get('vsc') or {}), (post.get('vsc') or {})
                dt = pv1.get('HOGAN.hogan.c_tag_stale_read', 0) - pv0.get('HOGAN.hogan.c_tag_stale_read', 0)
                if dt > dm:
                    notes.append(dict(step=label, note='settle-window cf_fixed digest attaches', settle_delta=dt-dm))
                return
    pre = rjson(label+'-pre.json') or {}
    post = rjson(label+'-post.json') or {}
    v0, v1 = (pre.get('vsc') or {}), (post.get('vsc') or {})
    if 'HOGAN.hogan.c_tag_stale_read' in v0 and 'HOGAN.hogan.c_tag_stale_read' in v1:
        d = v1['HOGAN.hogan.c_tag_stale_read'] - v0['HOGAN.hogan.c_tag_stale_read']
        if d != 0:
            fail(label, 'unexpected-cf-fixed-reads', delta=d)

def paced(label, rate, set_, measure, settle=None, purge_after=None, **extra):
    """Paced reads: `settle` unmeasured seconds, then `measure` seconds. With
    purge_after, the coverage purge is sent that long into the measured window.
    The boundary captures (smaps_rollup, full counters) are taken before the
    driver starts and after it ends, so none falls inside the window; the
    window's own deltas come from the one-second samples."""
    global quiet_window
    settle = a.settle if settle is None else settle
    pre = capture(label+'-pre')
    st = time.time()+2; mf = st+settle; en = mf+measure
    if purge_after is not None:
        extra['cov_purge_at'] = f'{mf+purge_after:.6f}'
    ctl('/mark', post=True)
    if purge_after is None:
        quiet_window = (st, mf, en)
    try:
        pr = drv_async(label, 'paced', rate=rate, set=set_, start=f'{st:.6f}', measure_from=f'{mf:.6f}', end=f'{en:.6f}',
                       workers=a.read_workers, grow_max=a.read_grow_max, side_workers=a.side_workers, refill_workers=a.refill_workers, **extra)
        s = drv_wait(label, pr)
    finally:
        if purge_after is None:
            quiet_window = None
    post = capture(label+'-post')
    s['window'] = dict(start=st, measure_from=mf, end=en, pre=pre['time'], post=post['time'])
    s['origin_since_mark'] = fetchstats()['since_mark']
    wjson(f'{label}.summary.json', s)
    return s

def closed(label, set_='uniform', clients=None, seconds=None, **extra):
    global quiet_window
    clients = clients or a.closed_clients
    seconds = seconds or a.closed_seconds
    pre = capture(label+'-pre')
    st = time.time()+2; mf = st+a.settle; en = mf+seconds
    ctl('/mark', post=True)
    quiet_window = (st, mf, en)
    try:
        pr = drv_async(label, 'closed', set=set_, workers=clients, start=f'{st:.6f}', measure_from=f'{mf:.6f}', end=f'{en:.6f}', **extra)
        s = drv_wait(label, pr)
    finally:
        quiet_window = None
    post = capture(label+'-post')
    s['window'] = dict(start=st, measure_from=mf, end=en, pre=pre['time'], post=post['time'])
    s['origin_since_mark'] = fetchstats()['since_mark']
    wjson(f'{label}.summary.json', s)
    return s

def expect_no_fetches(label, s):
    if s['origin_since_mark']['requests']:
        fail(label, 'origin-fetches', origin=s['origin_since_mark'])

def fill_and_verify(n):
    """Fresh store to n objects, drained and verified before measured reads."""
    h = headroom(0, n, a.initial_slope_ram, a.initial_slope_disk)
    wjson('headroom-fill.json', h)
    if not h['ok']:
        fail('fill', 'headroom', **h); return False
    s = fill('fill', n, 0)
    if s.get('guard_stopped'):
        fail('fill', 'guard-stopped', reason=s.get('guard_reason'), filled_to=s.get('filled_to')); return False
    dr = drain('fill-drain')
    if not dr['drained']:
        fail('fill', 'not-drained', busy=dr['busy']); return False
    tn, last = ten('fill-ten')
    inv = inventory('fill', n, last['vsc'])
    if not inv['ok']:
        fail('fill', 'inventory', bad=inv['bad']); return False
    read_hits('fill-probe', f'sample:0:{n}:{2*a.probe_keys}')
    return not failures

# ---------------------------------------------------------------- run types

def t_sizing():
    cps = [int(x) for x in a.checkpoints.split(',')]
    drain('empty-drain', 10)
    ten('cp-0')
    prev = 0; base = rjson('cp-0.ten.json')['summary']
    slope_ram, slope_disk = a.initial_slope_ram, a.initial_slope_disk
    # verified: the last checkpoint whose inventory and probes both passed.
    verified = 0; end_reason = 'all checkpoints reached'
    for cp in cps:
        h = headroom(prev, cp, slope_ram, slope_disk)
        wjson(f'cp-{cp}.headroom.json', h)
        if not h['ok']:
            end_reason = f'headroom guard before {cp}: mem_available {h["mem_available"]}, projected RAM {h["projected_ram"]:.0f}, disk_free {h["disk_free"]}, projected disk {h["projected_disk"]:.0f}'
            break
        fl = f'cp-{cp}-fill'
        s = fill(fl, cp, prev)
        n = s.get('filled_to', prev)
        if s.get('guard_stopped'):
            end_reason = f'headroom guard during fill towards {cp}: {s.get("guard_reason")}; stopped at {n}'
            if n > prev:
                c = checkpoint(f'cp-{n}', n, prev, fl)
                if c['inventory_ok'] and c['probe_ok']:
                    verified = n
                else:
                    end_reason += f'; verification failed at {n}'
            break
        if failures:
            end_reason = f'failure while filling to {cp}'
            break
        c = checkpoint(f'cp-{cp}', cp, prev, fl)
        if not c['inventory_ok']:
            end_reason = f'inventory verification failed at {cp}'
            break
        if not c['probe_ok']:
            end_reason = f'probe of old or new keys failed at {cp}'
            break
        cur = c['ten']
        slope_ram = max((cur['memory_current']['median']-base['memory_current']['median'])/(cp-prev), 0)
        slope_disk = max((cur['dir_allocated']['median']-base['dir_allocated']['median'])/(cp-prev), 0)
        base = cur; prev = cp; verified = cp
    wjson('sizing-end.json', dict(reached=verified, verified=verified, reason=end_reason))
    log('sizing ends; verified inventory', verified, end_reason)
    if verified:
        # Every verified key once, shuffled, origin fetches refused, with a
        # coverage bitmap; RAM after the audit is reported apart. Keys
        # filled after the last verified checkpoint are left out.
        capture('audit-pre', with_rollup=False)
        t0 = time.time()
        read_hits('audit', 'all-shuffled' if verified == POP else f'sample:0:{verified}:{verified}', workers=64, bitmap=True)
        wjson('audit-window.json', dict(start=t0, end=time.time(), keys=verified))
        capture('audit-post', with_rollup=False)
        ten('post-audit')

def t_reads():
    if not fill_and_verify(a.objects): return
    rates = [float(x) for x in a.rates.split(',')]
    for set_ in ('uniform', 'hot'):
        if set_ == 'hot':
            warm_hot('hot-warm')
            capture('hot-residency')
        for r in rates:
            label = f'{set_}-{int(r)}'
            s = paced(label, r, set_, a.sweep_seconds)
            expect_no_fetches(label, s)
            drain(label+'-drain')
            if failures: return
    s = paced('hot-baseline', a.hot_rate, 'hot', a.mix_seconds)
    expect_no_fetches('hot-baseline', s)
    drain('hot-baseline-drain')
    off = 0
    for mr in ([float(x) for x in a.mix_rates.split(',') if float(x) > 0] if TAGS or a.url_purge else []):
        label = f'mix-{int(mr)}'
        s = paced(label, a.hot_rate, 'hot', a.mix_seconds, mix_rate=mr, mix_offset=off)
        groups = s.get('mix_groups', 0)
        o = s['origin_since_mark']
        if o['requests'] != 10*groups or o['multi'] or o['hot']:
            fail(label, 'origin-fetches', expected=10*groups, origin=o)
        drain(label+'-drain')
        # Reuse outside timing: every replaced key is cached again.
        read_hits(label+'-reuse', f'groups:{off}:{groups}')
        off = s.get('mix_offset_next', off)
        if failures: return
    s = closed('closed', 'uniform')
    expect_no_fetches('closed', s)
    drain('final-drain')

def t_purge():
    if not fill_and_verify(a.objects): return
    warm_hot('hot-warm')
    capture('hot-residency')
    s = paced('purge', a.hot_rate, 'hot', a.baseline_seconds+a.after_seconds, purge_after=a.baseline_seconds, cov_purge=a.coverage)
    o = s['origin_since_mark']
    keys = (s.get('cov_purge') or {}).get('keys')
    unaffected = sum(v for k, v in o['by_class'].items() if k != a.coverage)
    if unaffected or o['by_class'].get(a.coverage) != keys or o['multi']:
        fail('purge', 'origin-fetches', expected_affected=keys, origin=o)
    drain('purge-drain')
    capture('purge-drained')
    # Outside timing: the refilled keys are reused, and a seeded sample of
    # unaffected keys shows no collateral invalidation.
    read_hits('purge-reuse', f'class:{a.coverage}')
    read_hits('purge-collateral', f'notclass:{a.coverage}:{a.collateral_keys}')

def t_calibration():
    if not fill_and_verify(a.objects): return
    rates = [float(x) for x in a.rates.split(',')]
    for set_ in ('uniform', 'hot'):
        if set_ == 'hot': warm_hot('hot-warm')
        for r in rates:
            label = f'{set_}-{int(r)}'
            s = paced(label, r, set_, a.sweep_seconds)
            expect_no_fetches(label, s)
            drain(label+'-drain', 10)
    closed('closed', 'uniform')
    # Origin capacity, straight to the origin with the same checks.
    for r in [float(x) for x in a.origin_rates.split(',')]:
        paced(f'origin-{int(r)}', r, 'uniform', a.sweep_seconds, cache=ORIGIN, allow_xkey=True)
    closed('origin-closed', 'uniform', cache=ORIGIN, allow_xkey=True)

def t_smoke_untagged(n):
    """malloc without tags has nothing to purge: paced and closed-loop reads
    with no origin fetch, a PURGE that must be refused (501), and a full
    shuffled read with origin fetches refused."""
    s = paced('smoke-reads', 2000, 'uniform', 10, settle=5)
    expect_no_fetches('smoke-reads', s)
    s = closed('smoke-closed', 'uniform', clients=16, seconds=5)
    expect_no_fetches('smoke-closed', s)
    req = urllib.request.Request(f'http://{CACHE}/o/00000000', method='PURGE', headers={'X-Purge-Tag': 'site'})
    try:
        code = urllib.request.urlopen(req, timeout=10).status
    except urllib.error.HTTPError as e:
        code = e.code
    wjson('purge-refused.json', dict(status=code))
    if code != 501:
        fail('smoke-purge-refused', 'purge-not-refused', status=code)
    read_hits('smoke-final', 'all-shuffled', bitmap=True)

def t_smoke():
    n = a.objects
    if not fill_and_verify(n): return
    if not TAGS:
        return t_smoke_untagged(n)
    lay = LAYOUT
    # Tag membership: one tag of each kind, disjoint keys; xkey reports the
    # number of objects each purge reached.
    g25 = lay['first_group_by_class']['c25']; u50 = lay['first_id_by_class']['c50']
    tags = ['c10', 'g%07d' % g25, 'u%08d' % u50]
    ctl('/mark', post=True)
    s = drv('smoke-purge-kinds', 'purge', tags=','.join(tags), workers=16)
    o = fetchstats()['since_mark']
    want = lay['class_keys']['c10'] + 10 + 1
    if o['requests'] != want or o['multi']:
        fail('smoke-purge-kinds', 'origin-fetches', expected=want, origin=o)
    read_hits('smoke-purge-kinds-reuse', 'class:c10')
    # No collateral invalidation: every key is still cached.
    read_hits('smoke-purge-kinds-collateral', 'all')
    # Paced reads with group purges, then a coverage purge with refill.
    s = paced('smoke-mix', 2000, 'hot', 10, settle=5, mix_rate=5, mix_offset=0)
    if s['origin_since_mark']['requests'] != 10*s.get('mix_groups', 0):
        fail('smoke-mix', 'origin-fetches', origin=s['origin_since_mark'])
    read_hits('smoke-mix-reuse', f'groups:0:{s.get("mix_groups", 0)}')
    s = paced('smoke-cov', 1000, 'hot', 25, settle=5, purge_after=5, cov_purge='c05')
    o = s['origin_since_mark']
    if o['by_class'].get('c05') != lay['class_keys']['c05'] or sum(v for k, v in o['by_class'].items() if k != 'c05'):
        fail('smoke-cov', 'origin-fetches', origin=o)
    drain('smoke-cov-drain')
    # Negative control: the purge is recorded as acknowledged but never sent,
    # so reading its keys must report stale deliveries.
    g = lay['first_group_by_class']['c50']
    neg = drv('smoke-negative-purge', 'purge', expect_fail=True, tags='g%07d' % g, workers=4, fault='skip-purge')
    neg_stale = neg.get('stale', 0)
    wjson('negative-control.json', dict(tag='g%07d' % g, stale=neg_stale, caught=neg_stale == 10, exit=neg.get('exit')))
    if neg_stale != 10:
        fail('smoke-negative-purge', 'negative-control-not-caught', stale=neg_stale)
    # A refused fetch must leave nothing in the cache: purge one key, read it
    # with the origin refusing (the read fails), then read it again with the
    # origin answering (one fetch, a valid body).
    u = lay['first_id_by_class']['c25']
    drv('smoke-refused-purge', 'purge', tags='u%08d' % u, workers=1, no_refill=True)
    oc0 = vstat(False).get('MAIN.n_objectcore')
    forbid(True)
    try:
        r1 = drv('smoke-refused-read', 'read', expect_fail=True, set=f'range:{u}:{u+1}', workers=1)
    finally:
        forbid(False)
    oc1 = vstat(False).get('MAIN.n_objectcore')
    ctl('/mark', post=True)
    r2 = drv('smoke-refused-refetch', 'read', set=f'range:{u}:{u+1}', workers=1)
    o = fetchstats()['since_mark']
    res = dict(id=u, refused_read_ok=r1.get('ok'), objectcore_before=oc0, objectcore_after_refused=oc1,
               refetch_ok=r2.get('ok'), refetch_origin_requests=o['requests'])
    wjson('refused-fetch.json', res)
    if r1.get('ok') or o['requests'] != 1 or r2.get('ok') != 1:
        fail('smoke-refused-fetch', 'refused-fetch-stored', **res)
    # Repair with a real purge, then purge everything and refill.
    drv('smoke-repair', 'purge', tags='g%07d' % g, workers=4)
    ctl('/mark', post=True)
    drv('smoke-site', 'purge', tags='site', workers=64)
    o = fetchstats()['since_mark']
    if o['requests'] != n or o['multi']:
        fail('smoke-site', 'origin-fetches', expected=n, origin=o)
    read_hits('smoke-final', 'all-shuffled', bitmap=True)

def t_ramcheck():
    """Fellow: objects whose bodies have left RAM can still be invalidated."""
    n = a.objects
    if not fill_and_verify(n): return
    before = capture('ramcheck-before')
    # Reading old keys with origin fetches refused must read bodies back from
    # disk: evidence they were no longer in RAM.
    k = 10*a.ramcheck_groups
    read_hits('ramcheck-old-read', f'range:{k}:{2*k}', workers=8)
    mid = capture('ramcheck-after-old-read')
    ctl('/mark', post=True)
    tags = ','.join('g%07d' % g for g in range(a.ramcheck_groups))
    drv('ramcheck-purge', 'purge', tags=tags, workers=8)
    o = fetchstats()['since_mark']
    after = capture('ramcheck-after')
    read_hits('ramcheck-reuse', f'range:0:{k}', workers=8)
    def eng(c): return {x: v for x, v in c['vsc'].items() if x.startswith(('FELLOW.', 'SLASH.', 'BUDDY.', 'MAIN.n_object', 'MAIN.n_objectcore', 'MAIN.n_expired', 'XKEY.'))}
    res = dict(purged_keys=k, origin_since_mark=o, before=eng(before), after_old_read=eng(mid), after=eng(after),
               device_reads_during_old_read={d: mid['diskstats'][d]['read_sectors']-before['diskstats'][d]['read_sectors'] for d in before['diskstats'] if d in mid['diskstats']},
               cgroup_io_before=before['cgroup']['io_stat'], cgroup_io_after_old_read=mid['cgroup']['io_stat'])
    dev = a.store_dev
    res['store_dev'] = dev
    res['store_dev_read_bytes_during_old_read'] = 512*res['device_reads_during_old_read'].get(dev, 0) if dev else None
    res['dsk_obj_get_during_old_read'] = (mid['vsc'].get('FELLOW.fellow.c_dsk_obj_get', 0)-before['vsc'].get('FELLOW.fellow.c_dsk_obj_get', 0))
    res['objects_in_ram_before'] = before['vsc'].get('MAIN.n_object')
    # The proof needs bodies out of RAM: fewer objects in memory than in
    # the cache, and the old keys' bodies read back from the store device.
    res['bodies_out_of_ram'] = (res['objects_in_ram_before'] is not None and res['objects_in_ram_before'] < n
                                and res['dsk_obj_get_during_old_read'] >= k and (res['store_dev_read_bytes_during_old_read'] or 0) > 0)
    wjson('ramcheck.json', res)
    if o['requests'] != k or o['multi']:
        fail('ramcheck', 'origin-fetches', expected=k, origin=o)
    if FELLOW and not res['bodies_out_of_ram']:
        fail('ramcheck', 'bodies-not-shown-out-of-ram', objects_in_ram=res['objects_in_ram_before'],
             dsk_obj_get=res['dsk_obj_get_during_old_read'], device_read_bytes=res['store_dev_read_bytes_during_old_read'])

# ---------------------------------------------------------------- restart

def probe_one(id_, sched):
    """One probe: a new connection, GET of a stored key, Connection: close.
    Refused connections are counted apart from other connect errors,
    timeouts and HTTP statuses. A hit carries two transaction ids in
    X-Vinyl."""
    r = dict(sched=sched, id=id_, sent=time.time())
    try:
        s = socket.create_connection(('127.0.0.1', a.http_port), timeout=a.probe_timeout)
    except ConnectionRefusedError:
        r.update(result='refused', done=time.time()); return r
    except socket.timeout:
        r.update(result='connect-timeout', done=time.time()); return r
    except OSError as e:
        r.update(result='connect-error', error=repr(e), done=time.time()); return r
    r['connected'] = time.time()
    buf = bytearray()
    try:
        s.settimeout(a.probe_timeout)
        s.sendall(b'GET /o/%08d HTTP/1.1\r\nHost: bench\r\nConnection: close\r\n\r\n' % id_)
        while True:
            b = s.recv(65536)
            if not b: break
            buf += b
    except socket.timeout:
        r.update(result='timeout', received=len(buf), done=time.time()); return r
    except OSError as e:
        r.update(result='reset' if not buf else 'error', error=repr(e), received=len(buf), done=time.time()); return r
    finally:
        s.close()
    r['done'] = time.time()
    head, sep, body = bytes(buf).partition(b'\r\n\r\n')
    if not sep:
        r.update(result='closed-without-response' if not buf else 'bad-response', received=len(buf)); return r
    lines = head.decode('latin-1').split('\r\n')
    try: status = int(lines[0].split()[1])
    except (IndexError, ValueError): r.update(result='bad-response'); return r
    h = {}
    for l in lines[1:]:
        k, _, v = l.partition(':'); h[k.strip().lower()] = v.strip()
    if h.get('transfer-encoding', '').lower() == 'chunked':
        out, rest = bytearray(), body
        while True:
            szl, _, rest = rest.partition(b'\r\n')
            try: n = int(szl.split(b';')[0], 16)
            except ValueError: break
            if n == 0: break
            out += rest[:n]; rest = rest[n+2:]
        body = bytes(out)
    r.update(result='http', status=status, hit=len(h.get('x-vinyl', '').split()) == 2,
             body_ok=(status == 200 and len(body) == a.body_size and body.startswith(b'id=%08d ' % id_)))
    return r

def probe_ids(n, skip_class_idx=None):
    """Every probe asks for a different stored key, so a refetch of one key
    cannot hide a later miss: k*stride mod n, with stride a prime that
    divides no population used here."""
    gcov = None
    if skip_class_idx is not None:
        gcov = (R/'group-cov.txt').read_bytes()
        skip_b = ord('0') + skip_class_idx
    k = 0
    while True:
        id_ = (k*1000003+12345) % n
        k += 1
        if gcov is not None and gcov[id_ // 10] == skip_b:
            continue
        yield id_

def run_probe(n, stop_ev, out, skip_class_idx=None):
    gen = probe_ids(n, skip_class_idx)
    futs = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=512) as ex:
        t0 = time.time(); k = 0
        while not stop_ev.is_set():
            due = t0+k*a.probe_interval
            d = due-time.time()
            if d > 0: time.sleep(d)
            futs.append(ex.submit(probe_one, next(gen), due))
            k += 1
        for f in futs:
            out.append(f.result())

def first_after(recs, t0, pred):
    xs = [r['sent'] for r in recs if pred(r)]
    return round(min(xs)-t0, 3) if xs else None

def summarise_probe(recs, t0, t_loaded):
    """Probe figures relative to t0, the moment the new vinyld was started."""
    before = [r for r in recs if r['sent'] < t0]
    after = [r for r in recs if r['sent'] >= t0]
    def counts(rs):
        c = {}
        for r in rs:
            k = r['result'] if r['result'] != 'http' else f"http {r['status']}"
            c[k] = c.get(k, 0)+1
        return c
    during = [r for r in after if t_loaded is None or r['sent'] < t_loaded]
    lag = sorted(r['sent']-r['sched'] for r in recs)
    return dict(probes=len(recs), before_start=len(before), after_start=len(after),
                first_connect_s=first_after(after, t0, lambda r: 'connected' in r),
                first_200_s=first_after(after, t0, lambda r: r.get('status') == 200),
                first_hit_200_s=first_after(after, t0, lambda r: r.get('status') == 200 and r.get('hit')),
                last_refused_s=(round(max(r['sent'] for r in after if r['result'] == 'refused')-t0, 3) if any(r['result'] == 'refused' for r in after) else None),
                results_after_start=counts(after), results_until_restored=counts(during),
                misses_until_restored=sum(1 for r in during if r.get('status') == 200 and not r.get('hit')),
                hits_until_restored=sum(1 for r in during if r.get('status') == 200 and r.get('hit')),
                misses_after_start=sum(1 for r in after if r.get('status') == 200 and not r.get('hit')),
                bad_bodies=sum(1 for r in after if r.get('status') == 200 and not r.get('body_ok')),
                send_lag_p99_ms=(round(1000*lag[int(.99*(len(lag)-1))], 3) if lag else None),
                send_lag_max_ms=(round(1000*lag[-1], 3) if lag else None))

def t_restart():
    """Fill and verify; optionally purge a coverage tag and/or synthetic
    unrelated tags to populate cf_tag_gen; drain; stop cleanly and time the
    stop; start a new vinyld on the same store while a probe asks for a
    different surviving key every probe-interval from before the start; time
    the first accepted connection, the first 200, the first hit and the end
    of the restore; then read every surviving key back with origin fetches
    refused."""
    global MGR, phase
    n = a.objects
    if not fill_and_verify(n): return
    expected_skipped, skip_class_idx = 0, None
    if a.restart_purge_tag:
        expected_skipped = LAYOUT['class_keys'][a.restart_purge_tag]
        skip_class_idx = ('c00', 'c05', 'c10', 'c25', 'c50').index(a.restart_purge_tag)
        drv('restart-purge-tag', 'purge', tags=a.restart_purge_tag, no_refill=True, workers=1)
        if failures: return
    if a.restart_synthetic_purges > 0:
        drv('restart-synthetic-purges', 'purge-synthetic', synthetic_count=a.restart_synthetic_purges, workers=64)
        if failures: return
        wait_rocksdb_idle('pre-stop-rocksdb')
    dr = drain('pre-stop-drain', seconds=a.stop_drain_seconds)
    v = vstat(False)
    capture('pre-stop')
    if not dr['drained'] or v.get('HOGAN.hogan.g_queue_items'):
        fail('pre-stop-drain', 'not-drained', drain=dr, queue_items=v.get('HOGAN.hogan.g_queue_items'))
        return
    if v.get('HOGAN.hogan.g_unsaved_bytes'):
        fail('pre-stop-durability', 'unsaved-objects', unsaved_bytes=v.get('HOGAN.hogan.g_unsaved_bytes'))
        return
    res = dict(objects=n, kill=a.restart_kill, restart_synthetic_purges=a.restart_synthetic_purges,
               restart_purge_tag=a.restart_purge_tag or None, expected_skipped=expected_skipped,
               before_stop={k: v.get(k) for k in v if k.startswith('HOGAN.hogan.') or k in ('MAIN.n_objectcore', 'MAIN.n_object')})
    phase = 'restart-stop'
    old = MGR
    restarting.set()
    t_stop = time.time()
    if a.restart_kill:
        os.kill(cache_main(), signal.SIGKILL)
        time.sleep(2)
        res['stop_command'] = dict(exit=None, output='child killed with SIGKILL')
    else:
        r = subprocess.run(['vinyladm', '-t', '300', '-T', f'127.0.0.1:{a.cli_port}', '-S', '/vsm/secret', 'stop'],
                           capture_output=True, text=True)
        res['stop_command'] = dict(exit=r.returncode, output=(r.stdout+r.stderr)[-2000:])
    t_child = time.time()
    os.kill(old, signal.SIGTERM)
    while pathlib.Path(f'/proc/{old}').exists() and time.time()-t_child < 120:
        time.sleep(.01)
    t_mgr = time.time()
    res.update(child_stop_seconds=round(t_child-t_stop, 3), manager_stop_seconds=round(t_mgr-t_child, 3))
    for _ in range(1000):
        if pathlib.Path('/vsm/exit-0').exists(): break
        time.sleep(.01)
    res['first_exit_status'] = pathlib.Path('/vsm/exit-0').read_text().strip() if pathlib.Path('/vsm/exit-0').exists() else None
    if res['stop_command'].get('exit') not in (0, None) or pathlib.Path(f'/proc/{old}').exists():
        fail('restart-stop', 'unclean-stop', **{k: res[k] for k in ('stop_command', 'child_stop_seconds', 'manager_stop_seconds')})
        wjson('restart.json', res); return
    # Start, with the probe already running.
    phase = 'restart-start'
    ctl('/mark', post=True)
    recs, stop_probe = [], threading.Event()
    pt = threading.Thread(target=run_probe, args=(n, stop_probe, recs, skip_class_idx), daemon=True)
    pt.start()
    time.sleep(.5)
    pathlib.Path('/vsm/restart-go').touch()
    for _ in range(3000):
        if pathlib.Path('/vsm/start-1').exists() and pathlib.Path('/vsm/start-1').read_text().strip(): break
        time.sleep(.001)
    t0 = float(pathlib.Path('/vsm/start-1').read_text())
    MGR = wait_manager(other_than=old)
    res['manager'] = proc(MGR)
    # Restore watch: the counters from the moment vinylstat can read them.
    watch, t_loaded, t_counters, child = [], None, None, None
    def find_child():
        try:
            c = cache_main()
            res['child'] = proc(c)
            # /proc/stat's btime is whole seconds; the age from uptime
            # is good to a clock tick.
            up = float(pathlib.Path('/proc/uptime').read_text().split()[0])
            res['child_started_s'] = round(time.time()-(up-res['child']['start_ticks']/CLK)-t0, 2)
            return c
        except (OSError, RuntimeError):
            return None
    while time.time()-t0 < a.restart_timeout:
        if not pathlib.Path(f'/proc/{MGR}').exists():
            fail('restart-start', 'manager-exited'); break
        if child is None:
            child = find_child()
        try:
            v = vstat(False, timeout=5)
            if 'HOGAN.hogan.g_loaded' in v:
                now = time.time()
                if t_counters is None: t_counters = now
                watch.append(dict(t=round(now-t0, 3), restored=v.get('HOGAN.hogan.c_restored'), skipped=v.get('HOGAN.hogan.c_restore_skip'),
                                  loaded=v.get('HOGAN.hogan.g_loaded'), objects=v.get('HOGAN.hogan.g_objects'),
                                  unclean_wipe=v.get('HOGAN.hogan.g_unclean_wipe'), objectcore=v.get('MAIN.n_objectcore'),
                                  restore_scan=v.get('HOGAN.hogan.g_restore_scan')))
                if v.get('HOGAN.hogan.g_loaded') == 1:
                    t_loaded = now; break
        except Exception:
            pass
        time.sleep(.2)
    # A short restore can end while the first counter read waits for the
    # child, before the loop has seen the child.
    if child is None:
        child = find_child()
    if t_loaded is None:
        fail('restart-start', 'restore-not-ended', waited=round(time.time()-t0, 1))
    time.sleep(a.probe_tail)
    stop_probe.set(); pt.join()
    restarting.clear()
    probe_origin = fetchstats()['since_mark']
    with (RAW/'restart-probe.jsonl').open('w') as f:
        for r in recs: f.write(json.dumps(r)+'\n')
    res.update(start_time=t0, counters_visible_s=(round(t_counters-t0, 3) if t_counters else None),
               restore_ended_s=(round(t_loaded-t0, 3) if t_loaded else None), restore_watch=watch,
               probe=summarise_probe(recs, t0, t_loaded), probe_origin=probe_origin)
    wjson('restart.json', res)
    log('restart', {k: res.get(k) for k in ('child_stop_seconds', 'manager_stop_seconds', 'child_started_s', 'restore_ended_s')}, res['probe'])
    if t_loaded is None: return
    phase = 'restart-after'
    drain('restart-drain')
    tn, last = ten('restart-ten')
    v = last['vsc']
    h = lambda k: v.get(f'HOGAN.hogan.{k}')
    checks = dict(unclean_wipe=(h('g_unclean_wipe'), 0), unclean=(h('g_unclean'), 0), loaded=(h('g_loaded'), 1))
    for k in ('c_persist_fail', 'c_write_fail', 'c_cap_nuke_objects', 'c_cap_nuke_disk', 'c_cap_nuke_stuck', 'c_disk_full',
              'c_too_big', 'c_unsaved_fail', 'c_rocksdb_bg_errors', 'c_body_read_fail', 'c_reload_fail', 'c_fail', 'c_ban_fail',
              'c_tag_purge_fail', 'c_tag_stale_read_fail', 'c_tag_stale_bad_record', 'g_write_failing'):
        checks[k] = (h(k), 0)
    # The loader accounts for every saved record; the read-back below shows
    # that each surviving object really came back.
    checks['restored_plus_skipped'] = ((h('c_restored') or 0)+(h('c_restore_skip') or 0), n)
    if a.restart_purge_tag:
        checks['restore_skipped'] = (h('c_restore_skip'), expected_skipped)
        checks['restore_kept'] = (h('c_restored'), n - expected_skipped)
    if h('c_tag_gen_read_fail') is not None:
        checks['c_tag_gen_read_fail'] = (h('c_tag_gen_read_fail'), 0)
    bad = {k: x for k, x in checks.items() if x[0] != x[1]}
    res['after'] = dict(checks=checks, bad=bad, restored=h('c_restored'), skipped=h('c_restore_skip'), newest=h('c_restore_newest'),
                        capped=h('c_restore_capped'), objects=h('g_objects'), objectcore=v.get('MAIN.n_objectcore'),
                        reject_held=h('g_tag_reject_held'), restore_scan=h('g_restore_scan'),
                        tag_history_entries=h('g_tag_history_entries'), tag_filter_bytes=h('g_tag_filter_bytes'),
                        tag_digests_checked=h('c_tag_digests_checked'), tag_filter_skip=h('c_tag_filter_skip'),
                        tag_gen_lookup=h('c_tag_gen_lookup'), tag_gen_match=h('c_tag_gen_match'),
                        tag_gen_read_fail=h('c_tag_gen_read_fail'), ten=tn)
    wjson('restart.json', res)
    if bad:
        fail('restart-after', 'restore-checks', bad=bad)
    # Every surviving key from the store: origin fetches refused.
    if a.restart_purge_tag:
        read_hits('restart-readback', f'notclass:{a.restart_purge_tag}', workers=64, bitmap=True)
        dead_n = min(10000, max(1, expected_skipped))
        r_dead = probe_retention('restart-purged-dead', f'class:{a.restart_purge_tag}:{dead_n}', workers=64)
        res['purged_dead_probe'] = dict(ids=r_dead.get('ids'), hits=r_dead.get('hits'), misses=r_dead.get('misses'),
                                        refused=r_dead.get('origin_fetches_refused'), stale=r_dead.get('stale'))
        wjson('restart.json', res)
        if r_dead.get('hits'):
            fail('restart-purged-dead', 'purged-key-resurrected', hits=r_dead.get('hits'))
    else:
        read_hits('restart-readback', 'all-shuffled', workers=64, bitmap=True)
    # The lowered limit is for measuring the scan with its per-record
    # checks, which is only worth a restart when this one skipped it.
    if a.second_restart_objects:
        if res['after'].get('restore_scan') == 1:
            second_restart(n)
        else:
            notes.append(dict(step='second-restart', note='not run: the capacity scan was not skipped', restore_scan=res['after'].get('restore_scan')))

def second_restart(n):
    """Stop cleanly once more and start with objects= lowered (from its
    second start on, cache-entry.sh uses HOGAN_OBJECTS_LATER), so the
    capacity scan runs and cuts. No traffic; the restore is watched and its
    counters recorded."""
    global MGR, phase
    phase = 'second-stop'
    drain('second-pre-stop-drain', seconds=a.stop_drain_seconds)
    res = dict(objects_limit=a.second_restart_objects)
    old = MGR
    restarting.set()
    t_stop = time.time()
    r = subprocess.run(['vinyladm', '-t', '600', '-T', f'127.0.0.1:{a.cli_port}', '-S', '/vsm/secret', 'stop'], capture_output=True, text=True)
    res['stop_command'] = dict(exit=r.returncode, output=(r.stdout+r.stderr)[-2000:])
    t_child = time.time()
    os.kill(old, signal.SIGTERM)
    while pathlib.Path(f'/proc/{old}').exists() and time.time()-t_child < 120:
        time.sleep(.01)
    res.update(child_stop_seconds=round(t_child-t_stop, 3), manager_stop_seconds=round(time.time()-t_child, 3))
    if r.returncode != 0 or pathlib.Path(f'/proc/{old}').exists():
        fail('second-stop', 'unclean-stop', **res); wjson('second-restart.json', res); return
    for _ in range(1000):
        if pathlib.Path('/vsm/exit-1').exists(): break
        time.sleep(.01)
    phase = 'second-start'
    pathlib.Path('/vsm/restart-go').touch()
    for _ in range(3000):
        if pathlib.Path('/vsm/start-2').exists() and pathlib.Path('/vsm/start-2').read_text().strip(): break
        time.sleep(.001)
    t0 = float(pathlib.Path('/vsm/start-2').read_text())
    MGR = wait_manager(other_than=old)
    watch, t_loaded = [], None
    while time.time()-t0 < a.restart_timeout:
        if not pathlib.Path(f'/proc/{MGR}').exists():
            fail('second-start', 'manager-exited'); break
        try:
            v = vstat(False, timeout=5)
            if 'HOGAN.hogan.g_loaded' in v:
                watch.append(dict(t=round(time.time()-t0, 3), objects=v.get('HOGAN.hogan.g_objects'), loaded=v.get('HOGAN.hogan.g_loaded'),
                                  restore_scan=v.get('HOGAN.hogan.g_restore_scan')))
                if v.get('HOGAN.hogan.g_loaded') == 1:
                    t_loaded = time.time(); break
        except Exception:
            pass
        time.sleep(.2)
    res.update(start_time=t0, restore_ended_s=(round(t_loaded-t0, 3) if t_loaded else None), restore_watch=watch)
    wjson('second-restart.json', res)
    if t_loaded is None:
        fail('second-start', 'restore-not-ended'); return
    restarting.clear()
    phase = 'second-after'
    drain('second-restart-drain')
    tn, last = ten('second-restart-ten')
    v = last['vsc']
    h = lambda k: v.get(f'HOGAN.hogan.{k}')
    res['after'] = dict(restored=h('c_restored'), skipped=h('c_restore_skip'), capped=h('c_restore_capped'), newest=h('c_restore_newest'),
                        objects=h('g_objects'), restore_scan=h('g_restore_scan'), unclean_wipe=h('g_unclean_wipe'),
                        cap_nuke_objects=h('c_cap_nuke_objects'), objectcore=v.get('MAIN.n_objectcore'),
                        tag_history_entries=h('g_tag_history_entries'), tag_filter_bytes=h('g_tag_filter_bytes'),
                        tag_digests_checked=h('c_tag_digests_checked'), tag_filter_skip=h('c_tag_filter_skip'),
                        tag_gen_lookup=h('c_tag_gen_lookup'), tag_gen_match=h('c_tag_gen_match'),
                        tag_gen_read_fail=h('c_tag_gen_read_fail'), ten=tn['rss'])
    wjson('second-restart.json', res)
    if h('g_unclean_wipe'):
        fail('second-after', 'unclean-wipe')

def detect_reaper(v_pre):
    extra_opts = {x.strip() for x in a.hogan_extra_options.split(',') if x.strip()}
    return (('HOGAN.hogan.c_reaper_pass' in v_pre) and
            ('reaper=off' not in extra_opts) and
            ((v_pre.get('HOGAN.hogan.g_tag_registry_bytes') or 0) > 0))

def t_cold_purge():
    """Fill N objects; warm hot (when coverage != site); purge coverage without
    refill while measuring foreground hot reads across the purge/walk window;
    drain (waiting for main's walker pass or Stage 5A reaper pass when present)
    and capture dead-object RAM/disk; insert M new keys under cap while
    measuring concurrent hot reads; then probe exact retention of unaffected
    originals, new keys, and purged keys."""
    global phase
    n, m = a.objects, a.new_objects
    h = headroom(0, n + m, a.initial_slope_ram, a.initial_slope_disk)
    wjson('headroom-fill.json', h)
    if not h['ok']:
        fail('fill-initial', 'headroom', **h); return
    s = fill('fill-initial', n, 0)
    fill_initial_end = time.time()
    if s.get('guard_stopped') or failures:
        if s.get('guard_stopped'):
            fail('fill-initial', 'guard-stopped', reason=s.get('guard_reason'), filled_to=s.get('filled_to'))
        return
    drain('fill-initial-drain')
    tn_pre, last_pre = ten('pre-purge')
    inv = inventory('fill-initial', n, last_pre['vsc'])
    if not inv['ok']:
        fail('fill-initial', 'inventory', bad=inv['bad']); return
    read_hits('fill-probe', f'sample:0:{n}:{min(2*a.probe_keys, n)}')
    if failures: return

    use_hot = a.coverage != 'site' and a.cold_hot_rate > 0
    if a.coverage != 'site':
        warm_cohort('hot-warm', 'hot')
        capture('pre-purge-warm')
        if failures: return

    v_pre = vstat(False)
    pre_walk_pass = v_pre.get('HOGAN.hogan.c_walk_pass', 0)
    has_walker = 'HOGAN.hogan.g_walk_running' in v_pre
    has_reaper = detect_reaper(v_pre)
    pre_reaper_pass = v_pre.get('HOGAN.hogan.c_reaper_pass', 0)
    pre_reaper_killed = v_pre.get('HOGAN.hogan.c_reaper_killed', 0)
    pre_reaper_overflow = v_pre.get('HOGAN.hogan.c_reaper_overflow', 0)
    out = dict(objects=n, new_objects=m, coverage=a.coverage, cold_wait=a.cold_wait,
               cold_hot_rate=a.cold_hot_rate if use_hot else 0, has_walker=has_walker,
               pre_walk_pass=pre_walk_pass, has_reaper=has_reaper,
               pre_reaper_pass=pre_reaper_pass, pre_reaper_killed=pre_reaper_killed,
               pre_reaper_overflow=pre_reaper_overflow)

    # Window 1: cold purge (+ active walker on main) with concurrent hot reads.
    if use_hot:
        s_w1 = paced('cold-walk-hot', a.cold_hot_rate, 'hot', 5 + a.cold_wait, settle=2,
                     purge_after=5, cov_purge=a.coverage, no_refill=True, carriers_limit=n)
        o1 = s_w1.get('origin_since_mark') or {}
        if o1.get('requests'):
            fail('cold-walk-hot', 'origin-fetches', origin=o1)
    else:
        drv('cold-purge-only', 'purge', tags=a.coverage, no_refill=True, carriers_limit=n, workers=1)
    if failures:
        wjson('cold-purge.json', out); return

    # On main (walk=on), wait for at least one full walker pass to finish BEFORE
    # draining Vinyl's expiry mailbox and Hogan's delete writer queue. On Stage
    # 5A (reaper=on), wait for at least one reaper pass to finish.
    if has_walker:
        phase = 'walker-wait'
        wt0 = time.time(); wv = vstat(False)
        while time.time() - wt0 < 120:
            wv = vstat(False)
            if (wv.get('HOGAN.hogan.c_walk_pass', 0) > pre_walk_pass and
                    wv.get('HOGAN.hogan.g_walk_running', 0) == 0):
                break
            time.sleep(0.5)
        out['walk_wait'] = dict(seconds=round(time.time() - wt0, 2),
                                walk_pass=wv.get('HOGAN.hogan.c_walk_pass'),
                                walk_running=wv.get('HOGAN.hogan.g_walk_running'),
                                walk_killed=wv.get('HOGAN.hogan.c_walk_killed'))
    elif has_reaper:
        phase = 'reaper-wait'
        wt0 = time.time(); wv = vstat(False)
        while time.time() - wt0 < 120:
            wv = vstat(False)
            if wv.get('HOGAN.hogan.c_reaper_pass', 0) > pre_reaper_pass:
                break
            time.sleep(0.5)
        out['reaper_wait'] = dict(seconds=round(time.time() - wt0, 2),
                                  reaper_pass=wv.get('HOGAN.hogan.c_reaper_pass'),
                                  reaper_pass_delta=wv.get('HOGAN.hogan.c_reaper_pass', 0) - pre_reaper_pass,
                                  reaper_killed=wv.get('HOGAN.hogan.c_reaper_killed'),
                                  reaper_killed_delta=wv.get('HOGAN.hogan.c_reaper_killed', 0) - pre_reaper_killed,
                                  reaper_overflow=wv.get('HOGAN.hogan.c_reaper_overflow'))
    drain('post-purge-drain', seconds=max(a.drain_seconds, 120))
    if a.coverage == 'site' and (n >= 100000 or a.cold_wait >= 30):
        rem = 38.0 - (time.time() - fill_initial_end)
        if rem > 0:
            phase = 'idle-compaction-wait'
            time.sleep(rem)
    wait_rocksdb_idle('post-purge-rocksdb')
    tn_mid, last_mid = ten('post-purge')

    # Window 2: insert M new keys under object cap, with concurrent hot reads.
    pre_ins = capture('insert-pre')
    if use_hot:
        st = time.time() + 2; mf = st + 2
        en = mf + max(300, int(m / 1000) + 60)
        stop_p = R/'cold-insert-hot.stop'
        if stop_p.exists(): stop_p.unlink()
        ctl('/mark', post=True)
        pr = drv_async('cold-insert-hot', 'paced', rate=a.cold_hot_rate, set='hot',
                       start=f'{st:.6f}', measure_from=f'{mf:.6f}', end=f'{en:.6f}',
                       workers=a.read_workers, side_workers=a.side_workers, refill_workers=a.refill_workers,
                       stop_file=str(stop_p))
        time.sleep(max(0, (mf + 3) - time.time()))
        fill_t0 = time.time()
        s_new = fill('fill-new', n + m, n)
        fill_t1 = time.time()
        time.sleep(3)
        stop_p.touch()
        s_ih = drv_wait('cold-insert-hot', pr)
        post_ins = capture('insert-post')
        s_ih['window'] = dict(start=st, measure_from=mf, end=s_ih.get('actual_end') or time.time(),
                              pre=pre_ins['time'], post=post_ins['time'])
        s_ih['origin_since_mark'] = fetchstats()['since_mark']
        wjson('cold-insert-hot.summary.json', s_ih)
        o2 = s_ih['origin_since_mark']
        if o2.get('hot') or o2.get('multi') or o2.get('requests') != m:
            fail('cold-insert-hot', 'origin-fetches', expected_new=m, origin=o2)
    else:
        ctl('/mark', post=True)
        fill_t0 = time.time()
        s_new = fill('fill-new', n + m, n)
        fill_t1 = time.time()
        post_ins = capture('insert-post')
        o2 = fetchstats()['since_mark']
        if o2.get('multi') or o2.get('requests') != m:
            fail('fill-new', 'origin-fetches', expected_new=m, origin=o2)
    out['fill_new_window'] = dict(start=fill_t0, end=fill_t1, seconds=round(fill_t1 - fill_t0, 3),
                                  rate_per_s=s_new.get('rate_per_s'))
    if s_new.get('guard_stopped'):
        fail('fill-new', 'guard-stopped', reason=s_new.get('guard_reason'), filled_to=s_new.get('filled_to'))
    drain('post-insert-drain', seconds=max(a.drain_seconds, 120))
    wait_rocksdb_idle('post-insert-rocksdb')
    tn_post, last_post = ten('post-insert')

    # Exact retention and freshness checks.
    dead_n = min(10000, max(1, n // 4))
    refetch_n = min(1000, max(1, n // 4))
    ret = {}
    if a.coverage != 'site':
        r_orig = probe_retention('retain-originals', f'notclass-range:{a.coverage}:0:{n}')
        ret['originals'] = {k: r_orig.get(k) for k in ('ids', 'hits', 'misses', 'hit_pct', 'origin_fetches_refused', 'stale')}
        r_new = probe_retention('retain-new', f'range:{n}:{n+m}')
        ret['new'] = {k: r_new.get(k) for k in ('ids', 'hits', 'misses', 'hit_pct', 'origin_fetches_refused', 'stale')}
        r_dead = probe_retention('verify-purged-dead', f'class-range:{a.coverage}:0:{n//2}:{dead_n}')
        ret['purged_dead'] = {k: r_dead.get(k) for k in ('ids', 'hits', 'misses', 'hit_pct', 'origin_fetches_refused', 'stale')}
        if r_dead.get('hits'):
            fail('verify-purged-dead', 'purged-key-served', hits=r_dead.get('hits'))
        ctl('/mark', post=True)
        r_ref = drv('verify-purged-refetch', 'read', set=f'class-range:{a.coverage}:{n//2}:{n}:{refetch_n}', workers=32)
        oref = fetchstats()['since_mark']
        ret['purged_refetch'] = dict(ids=r_ref.get('ids'), ok=r_ref.get('ok'), stale=r_ref.get('stale'), origin=oref)
        if oref.get('requests') != r_ref.get('ids') or oref.get('multi') or r_ref.get('stale'):
            fail('verify-purged-refetch', 'refetch-mismatch', expected=r_ref.get('ids'), origin=oref, stale=r_ref.get('stale'))
    else:
        r_new = probe_retention('retain-new', f'range:{n}:{n+m}')
        ret['new'] = {k: r_new.get(k) for k in ('ids', 'hits', 'misses', 'hit_pct', 'origin_fetches_refused', 'stale')}
        r_dead = probe_retention('verify-purged-dead', f'sample:0:{n//2}:{dead_n}')
        ret['purged_dead'] = {k: r_dead.get(k) for k in ('ids', 'hits', 'misses', 'hit_pct', 'origin_fetches_refused', 'stale')}
        if r_dead.get('hits'):
            fail('verify-purged-dead', 'purged-key-served', hits=r_dead.get('hits'))
        ctl('/mark', post=True)
        r_ref = drv('verify-purged-refetch', 'read', set=f'sample:{n//2}:{n}:{refetch_n}', workers=32)
        oref = fetchstats()['since_mark']
        ret['purged_refetch'] = dict(ids=r_ref.get('ids'), ok=r_ref.get('ok'), stale=r_ref.get('stale'), origin=oref)
        if oref.get('requests') != r_ref.get('ids') or oref.get('multi') or r_ref.get('stale'):
            fail('verify-purged-refetch', 'refetch-mismatch', expected=r_ref.get('ids'), origin=oref, stale=r_ref.get('stale'))
    out['retention'] = ret
    wjson('cold-purge.json', out)

def t_old_objects():
    """Fill N objects (>RAM), purge and refill every distinct group tag in
    --old-refill-class so thousands of distinct previously-purged tags exist in
    cf_tag_gen, fire --old-purges distinct synthetic unrelated purges, wait for
    RocksDB flushes/compactions to settle, then run 30s paced and closed-loop
    reads across (A) >RAM uniform stubs, (B) RAM-resident never-purged hot, and
    (C) RAM-resident refilled cohort carrying distinct previously-purged group
    tags."""
    if not fill_and_verify(a.objects): return
    ctl('/mark', post=True)
    s_ref = drv('refill-class-groups', 'purge-class-groups', purge_class_groups=a.old_refill_class, workers=64)
    o = fetchstats()['since_mark']
    unaffected = sum(v for k, v in o['by_class'].items() if k != a.old_refill_class)
    if unaffected or o['by_class'].get(a.old_refill_class) != s_ref.get('affected') or o['multi']:
        fail('refill-class-groups', 'origin-fetches', expected=s_ref.get('affected'), origin=o); return
    drain('refill-drain')
    if a.old_purges > 0:
        drv('synthetic-purges', 'purge-synthetic', synthetic_count=a.old_purges, workers=64)
        if failures: return
    drain('post-purges-drain')
    wait_rocksdb_idle('post-purges-rocksdb')
    ten('post-purges')

    # Phase A: >RAM uniform reads (stub-heavy).
    for r in [float(x) for x in a.old_uniform_rates.split(',') if x.strip()]:
        label = f'uniform-{int(r)}'
        s = paced(label, r, 'uniform', a.sweep_seconds)
        expect_no_fetches(label, s)
        drain(label+'-drain')
        if failures: return
    s = closed('closed-uniform', 'uniform')
    expect_no_fetches('closed-uniform', s)
    drain('closed-uniform-drain')
    if failures: return

    # Phase B: RAM-resident hot reads (never-purged tags).
    warm_cohort('hot-warm', 'hot')
    capture('hot-residency')
    if failures: return
    for r in [float(x) for x in a.old_hot_rates.split(',') if x.strip()]:
        label = f'hot-{int(r)}'
        s = paced(label, r, 'hot', a.sweep_seconds)
        expect_no_fetches(label, s)
        expect_no_stale_reads(label, s)
        drain(label+'-drain')
        if failures: return
    s = closed('closed-hot', 'hot')
    expect_no_fetches('closed-hot', s)
    expect_no_stale_reads('closed-hot', s)
    drain('closed-hot-drain')
    if failures: return

    # Phase C: RAM-resident refilled cohort (distinct previously-purged group tags).
    cohort_spec = f'cohort-groups:{a.old_refill_class}:{a.old_refill_groups}'
    warm_cohort('refilled-warm', cohort_spec)
    capture('refilled-residency')
    if failures: return
    for r in [float(x) for x in a.old_hot_rates.split(',') if x.strip()]:
        label = f'refilled-{int(r)}'
        s = paced(label, r, cohort_spec, a.sweep_seconds)
        expect_no_fetches(label, s)
        expect_no_stale_reads(label, s)
        drain(label+'-drain')
        if failures: return
    s = closed('closed-refilled', cohort_spec)
    expect_no_fetches('closed-refilled', s)
    expect_no_stale_reads('closed-refilled', s)
    drain('final-drain')

def t_reaper_load():
    """Fill N objects; run selected foreground paced-read phases (baseline,
    broad c50 purge without refill, 1/s trickle mix, synthetic purge overflow)
    against a >RAM working set untouched by the purges, waiting for cooldown
    between active reaper phases."""
    global phase
    n = a.objects
    if not fill_and_verify(n): return
    load_set = a.reaper_load_set
    if load_set.startswith('cohort-groups:c00:'):
        req_g = int(load_set.split(':', 2)[2])
        avail_g = LAYOUT['class_keys']['c00'] // 10
        if avail_g > 0:
            load_set = f'cohort-groups:c00:{min(req_g, avail_g)}'
    v0 = vstat(False)
    has_reaper = detect_reaper(v0)
    phases = [x.strip() for x in a.reaper_load_phases.split(',') if x.strip()]
    out = dict(objects=n, load_set=load_set, load_rate=a.reaper_load_rate,
               phases=phases, has_reaper=has_reaper, phase_meta={})

    def wait_cooldown(prev_pass_done_t):
        global phase
        if prev_pass_done_t is not None and a.reaper_cooldown_wait > 0:
            rem = a.reaper_cooldown_wait - (time.time() - prev_pass_done_t)
            if rem > 0:
                phase = 'cooldown-wait'
                time.sleep(rem)

    last_purge_pass_done_t = None
    for p in phases:
        if p == 'baseline':
            s = paced('load-baseline', a.reaper_load_rate, load_set, a.reaper_baseline_seconds)
            expect_no_fetches('load-baseline', s)
            drain('load-baseline-drain')
        elif p == 'broad':
            wait_cooldown(last_purge_pass_done_t)
            vp0 = vstat(False)
            s = paced('load-broad', a.reaper_load_rate, load_set, 5 + a.reaper_broad_seconds,
                      settle=a.settle, purge_after=5, cov_purge='c50', no_refill=True, carriers_limit=n)
            expect_no_fetches('load-broad', s)
            # If reaper=on and pass did not finish during window, wait up to 120s for pass completion
            if has_reaper:
                phase = 'load-broad-reaper-wait'
                wt0 = time.time()
                while time.time() - wt0 < 120:
                    if vstat(False).get('HOGAN.hogan.c_reaper_pass', 0) > vp0.get('HOGAN.hogan.c_reaper_pass', 0):
                        break
                    time.sleep(0.5)
            drain('load-broad-drain', seconds=max(a.drain_seconds, 120))
            wait_rocksdb_idle('load-broad-rocksdb')
            vp1 = vstat(False)
            out['phase_meta']['load-broad'] = dict(
                reaper_pass_delta=vp1.get('HOGAN.hogan.c_reaper_pass', 0) - vp0.get('HOGAN.hogan.c_reaper_pass', 0),
                reaper_killed_delta=vp1.get('HOGAN.hogan.c_reaper_killed', 0) - vp0.get('HOGAN.hogan.c_reaper_killed', 0),
                reaper_overflow_delta=vp1.get('HOGAN.hogan.c_reaper_overflow', 0) - vp0.get('HOGAN.hogan.c_reaper_overflow', 0))
            last_purge_pass_done_t = time.time()
        elif p == 'trickle':
            wait_cooldown(last_purge_pass_done_t)
            vp0 = vstat(False)
            s = paced('load-trickle', a.reaper_load_rate, load_set, a.reaper_trickle_seconds,
                      settle=a.settle, mix_rate=1, mix_offset=0)
            groups = s.get('mix_groups', 0)
            o = s['origin_since_mark']
            if o['requests'] != 10 * groups or o['multi'] or o['by_class'].get('c00'):
                fail('load-trickle', 'origin-fetches', expected=10*groups, origin=o)
            vp_end = vstat(False)
            drain('load-trickle-drain')
            wait_rocksdb_idle('load-trickle-rocksdb')
            vp1 = vstat(False)
            out['phase_meta']['load-trickle'] = dict(
                mix_groups=groups,
                in_window_reaper_pass_delta=vp_end.get('HOGAN.hogan.c_reaper_pass', 0) - vp0.get('HOGAN.hogan.c_reaper_pass', 0),
                in_window_reaper_killed_delta=vp_end.get('HOGAN.hogan.c_reaper_killed', 0) - vp0.get('HOGAN.hogan.c_reaper_killed', 0),
                total_reaper_pass_delta=vp1.get('HOGAN.hogan.c_reaper_pass', 0) - vp0.get('HOGAN.hogan.c_reaper_pass', 0),
                total_reaper_killed_delta=vp1.get('HOGAN.hogan.c_reaper_killed', 0) - vp0.get('HOGAN.hogan.c_reaper_killed', 0),
                reaper_overflow_delta=vp1.get('HOGAN.hogan.c_reaper_overflow', 0) - vp0.get('HOGAN.hogan.c_reaper_overflow', 0))
            last_purge_pass_done_t = time.time()
        elif p == 'overflow':
            wait_cooldown(last_purge_pass_done_t)
            vp0 = vstat(False)
            pre = capture('load-overflow-pre')
            st = time.time() + 2; mf = st + a.settle; en = mf + 5 + a.reaper_overflow_seconds
            ctl('/mark', post=True)
            phase = 'load-overflow'
            pr = drv_async('load-overflow', 'paced', rate=a.reaper_load_rate, set=load_set,
                           start=f'{st:.6f}', measure_from=f'{mf:.6f}', end=f'{en:.6f}',
                           workers=a.read_workers, side_workers=a.side_workers, refill_workers=a.refill_workers)
            time.sleep(max(0, (mf + 5) - time.time()))
            t_ovf_start = time.time()
            s_ovf = drv('load-overflow-purges', 'purge-synthetic', synthetic_count=a.reaper_overflow_purges, workers=64)
            t_ovf_end = time.time()
            phase = 'load-overflow'
            s = drv_wait('load-overflow', pr)
            post = capture('load-overflow-post')
            s['window'] = dict(start=st, measure_from=mf, end=en, pre=pre['time'], post=post['time'])
            s['origin_since_mark'] = fetchstats()['since_mark']
            s['overflow_purge'] = dict(started=t_ovf_start, finished=t_ovf_end,
                                       elapsed_seconds=round(t_ovf_end - t_ovf_start, 3),
                                       count=a.reaper_overflow_purges, purges_per_s=s_ovf.get('purges_per_s'))
            wjson('load-overflow.summary.json', s)
            expect_no_fetches('load-overflow', s)
            vp_end = vstat(False)
            if has_reaper:
                phase = 'load-overflow-reaper-wait'
                wt0 = time.time()
                while time.time() - wt0 < 180:
                    if vstat(False).get('HOGAN.hogan.c_reaper_pass', 0) > vp0.get('HOGAN.hogan.c_reaper_pass', 0):
                        break
                    time.sleep(0.5)
            drain('load-overflow-drain', seconds=max(a.drain_seconds, 120))
            wait_rocksdb_idle('load-overflow-rocksdb')
            vp1 = vstat(False)
            out['phase_meta']['load-overflow'] = dict(
                overflow_purges=a.reaper_overflow_purges,
                purge_elapsed_s=round(t_ovf_end - t_ovf_start, 3),
                in_window_reaper_pass_delta=vp_end.get('HOGAN.hogan.c_reaper_pass', 0) - vp0.get('HOGAN.hogan.c_reaper_pass', 0),
                in_window_reaper_overflow_delta=vp_end.get('HOGAN.hogan.c_reaper_overflow', 0) - vp0.get('HOGAN.hogan.c_reaper_overflow', 0),
                total_reaper_pass_delta=vp1.get('HOGAN.hogan.c_reaper_pass', 0) - vp0.get('HOGAN.hogan.c_reaper_pass', 0),
                total_reaper_overflow_delta=vp1.get('HOGAN.hogan.c_reaper_overflow', 0) - vp0.get('HOGAN.hogan.c_reaper_overflow', 0),
                reaper_killed_delta=vp1.get('HOGAN.hogan.c_reaper_killed', 0) - vp0.get('HOGAN.hogan.c_reaper_killed', 0),
                tag_gen_read_fail_delta=vp1.get('HOGAN.hogan.c_tag_gen_read_fail', 0) - vp0.get('HOGAN.hogan.c_tag_gen_read_fail', 0))
            last_purge_pass_done_t = time.time()
        else:
            fail('reaper-load', 'unknown-phase', phase=p)
        if failures: break
    wjson('reaper-load.json', out)

def t_lifecycle():
    """Time a clean stop and readiness, then verify retained data or cold refill."""
    global MGR, phase
    if not fill_and_verify(a.objects): return
    dr = drain('lifecycle-drain', seconds=a.stop_drain_seconds)
    if not dr['drained']:
        fail('lifecycle', 'not-drained', drain=dr)
        return
    capture('pre-stop')
    old = MGR
    restarting.set()
    phase = 'lifecycle-stop'
    t0 = time.monotonic()
    r = subprocess.run(['vinyladm', '-t', '300', '-T', f'127.0.0.1:{a.cli_port}', '-S', '/vsm/secret', 'stop'], capture_output=True, text=True)
    child_stop = time.monotonic()-t0
    if r.returncode:
        fail('lifecycle', 'stop-failed', output=r.stdout+r.stderr)
        return
    os.kill(old, signal.SIGTERM)
    deadline = time.monotonic()+120
    while not pathlib.Path('/vsm/exit-0').exists() and time.monotonic()<deadline: time.sleep(.01)
    if not pathlib.Path('/vsm/exit-0').exists() or pathlib.Path('/vsm/exit-0').read_text().strip() != '0':
        fail('lifecycle', 'manager-stop-failed')
        return
    stop_seconds = time.monotonic()-t0
    phase = 'lifecycle-start'
    t1 = time.monotonic()
    pathlib.Path('/vsm/restart-go').touch()
    MGR = wait_manager(other_than=old)
    wait_ready(a.restart_timeout)
    ready_seconds = time.monotonic()-t1
    restarting.clear()
    capture('post-start')
    ctl('/mark', post=True)
    t2 = time.monotonic()
    if MALLOC:
        drv('restart-cold-refill', 'fill', to=a.objects, workers=a.fill_workers)
        o = fetchstats()['since_mark']
        if o['requests'] != a.objects or o['multi']:
            fail('lifecycle', 'cold-refill-count', origin=o)
    else:
        read_hits('restart-retained-audit', 'all-shuffled', workers=64, bitmap=True)
    audit_seconds = time.monotonic()-t2
    wjson('lifecycle.json', dict(objects=a.objects, child_stop_seconds=child_stop, stop_seconds=stop_seconds,
                               ready_seconds=ready_seconds, audit_or_refill_seconds=audit_seconds,
                               retained=not MALLOC, stop_output=r.stdout+r.stderr))
    drain('lifecycle-final-drain')

def t_fill_loss():
    """How many objects a full-speed fill leaves unkept. Fills, drains, then
    reads every key back with origin fetches refused. Objects that were not
    saved, or that cannot be served afterwards, are the result and do not
    fail the run, nor does a key the origin was asked for twice; a failed
    request, a wrong body and an engine fault do."""
    n = a.objects
    h = headroom(0, n, a.initial_slope_ram, max(a.initial_slope_disk, a.body_size))
    wjson('headroom-fill.json', h)
    if not h['ok']:
        fail('fill', 'headroom', **h); return
    before = capture('fill-loss-before', with_rollup=False)
    s = fill('fill', n, 0, count_failed=a.count_failed_fetches)
    if s.get('guard_stopped'):
        fail('fill', 'guard-stopped', reason=s.get('guard_reason'), filled_to=s.get('filled_to')); return
    if failures: return
    # Duplicate origin requests can follow eviction or an internal restart;
    # neither establishes that a completed response was lost. A key never
    # fetched is a fault. With failed fetches counted, a request can fail before the cache reaches the
    # origin, so a key the origin never saw is reported instead.
    fs = fetchstats()
    if fs['distinct'] != n and not a.count_failed_fetches:
        fail('fill', 'keys-not-fetched', total=fs['total'], distinct=fs['distinct'])
    at_end = capture('fill-loss-fill-end', with_rollup=False)
    dr = drain('fill-drain')
    if not dr['drained']:
        fail('fill-loss', 'not-drained', drain=dr); return
    v = capture('fill-loss-drained', with_rollup=False)['vsc']
    rb = probe_retention('readback', f'range:0:{n}')
    # The cache started empty, so a counter's value is what this run added.
    hogan = lambda k, vsc=v: vsc.get(f'HOGAN.hogan.{k}') or 0
    faults = {k: hogan(k) for k in HOGAN_FAULTS if hogan(k)}
    if faults:
        fail('fill-loss', 'engine-fault', **faults)
    secs = s.get('elapsed_seconds') or 0
    mib_per_s = lambda b: b/secs/2**20 if secs else None
    dev = a.store_dev
    written = lambda c: 512*c['diskstats'][dev]['written_sectors'] if dev in c['diskstats'] else None
    out = dict(objects=n, body_size=a.body_size, fill_workers=a.fill_workers, fill_rate_limit=a.fill_rate or None, fill_seconds=secs,
               fill_rate_per_s=s.get('rate_per_s'),
               successful_requests_per_s=s.get('ok', 0)/secs if secs else None,
               attempted_mib_per_s=mib_per_s(n*a.body_size),
               response_body_bytes=s.get('response_body_bytes'),
               fill_mib_per_s=mib_per_s(s.get('response_body_bytes', 0)),
               successful_mib_per_s=mib_per_s(s.get('ok', 0)*a.body_size),
               # Until the fill ended: what the writer took in, against what the fill brought.
               saved_mib_per_s=mib_per_s(hogan('c_persist_bytes', at_end['vsc'])),
               device_mib_per_s=mib_per_s(written(at_end)-written(before)) if written(before) is not None else None,
               origin_fetches=fs['total'], keys_fetched_more_than_once=fs['multi'],
               waited_for_queue_room=hogan('c_queue_wait'), turned_away_queue_full=hogan('c_queue_full'), saved=hogan('c_persist'),
               attempts_minus_save_operations=n-hogan('c_persist'),
               saved_deletions=hogan('c_delete'), cancelled_saves=hogan('c_cancel'),
               readback=dict(ids=rb.get('ids'), served=rb.get('hits'), not_served=rb.get('misses')),
               not_kept_counters={k: hogan(k) for k in HOGAN_NOT_KEPT if hogan(k)},
               objects_after_drain=hogan('g_objects'), unsaved_bytes_after_drain=hogan('g_unsaved_bytes'),
               n_expired=v.get('MAIN.n_expired'), n_lru_nuked=v.get('MAIN.n_lru_nuked'), drained=dr.get('drained'),
               # Every counter that moved, so one the engine adds or renames shows without a change here.
               counters={k[len('HOGAN.hogan.'):]: x for k, x in sorted(v.items()) if k.startswith('HOGAN.hogan.c_') and x})
    if a.count_failed_fetches:
        # The drained snapshot precedes the read-back, whose refused fetches
        # also count as failed fetches.
        out.update(fill_failed=s.get('fill_failed'), fill_failed_transport=s.get('fill_failed_transport'),
                   fill_failed_truncated=s.get('fill_failed_truncated'), fill_failed_status=s.get('fill_failed_status'),
                   fill_failed_status_codes=s.get('fill_failed_status_codes'), fill_ok=s.get('ok'),
                   keys_not_fetched=n-fs['distinct'],
                   fetch_failed=v.get('MAIN.fetch_failed'), n_lru_limited=v.get('MAIN.n_lru_limited'))
    wjson('fill-loss.json', out)
    log('fill-loss', {k: out[k] for k in ('fill_rate_per_s', 'origin_fetches', 'waited_for_queue_room', 'saved', 'attempts_minus_save_operations')}, out['readback'])

TYPES = dict(lifecycle=t_lifecycle, sizing=t_sizing, reads=t_reads, purge=t_purge, calibration=t_calibration, smoke=t_smoke,
             ramcheck=t_ramcheck, restart=t_restart,
             **{'cold-purge': t_cold_purge, 'old-objects': t_old_objects, 'reaper-load': t_reaper_load, 'fill-loss': t_fill_loss})

def wait_ready(timeout=600):
    t0 = time.time()
    while time.time()-t0 < timeout:
        if not pathlib.Path(f'/proc/{MGR}').exists():
            raise RuntimeError('vinyld manager exited')
        try:
            if urllib.request.urlopen(f'http://{CACHE}/__ready', timeout=2).status == 200:
                return time.time()-t0
        except Exception:
            pass
        time.sleep(.1)
    raise RuntimeError('cache not ready')

def store_device():
    """The store's partition as /proc/diskstats names it and its whole disk
    as io.stat names it (major:minor), so device and cgroup I/O are read
    from that one device. Both are None when /store is not on a block
    device, as with a host directory shared into a virtual machine."""
    st = os.stat('/store')
    sysdir = pathlib.Path(f'/sys/dev/block/{os.major(st.st_dev)}:{os.minor(st.st_dev)}')
    if not sysdir.exists():
        return None, None
    real = sysdir.resolve()
    disk = real.parent if (real/'partition').exists() else real
    return real.name, (disk/'dev').read_text().strip()

def main():
    global origin, CG, LOADCG, phase, LAYOUT, MGR
    R.mkdir(exist_ok=True); RAW.mkdir(exist_ok=True)
    if a.store_dev is None and a.store_disk_majmin is None:
        a.store_dev, a.store_disk_majmin = store_device()
        if a.store_dev is None:
            notes.append(dict(step='startup', note='/store is not on a block device: no device or cgroup I/O figures'))
    wjson('settings.json', dict(args=vars(a), population=POP, started=time.time()))
    lay_cmd = [DRV, '-action', 'layout', '-population', str(POP), '-seed', str(a.seed), '-hot', str(a.hot), '-body-size', str(a.body_size),
               '-ids-out', str(R/'hot-ids.txt'), '-group-cov-out', str(R/'group-cov.txt')]
    srv_cmd = [DRV, '-action', 'serve', '-listen', ORIGIN, '-control', CONTROL[7:], '-population', str(POP),
               '-seed', str(a.seed), '-hot', str(a.hot), '-body-size', str(a.body_size)]
    if HOT_LIMIT > 0:
        lay_cmd += ['-hot-limit', str(HOT_LIMIT)]
        srv_cmd += ['-hot-limit', str(HOT_LIMIT)]
    if a.extra_tags > 0:
        lay_cmd += ['-extra-tags', str(a.extra_tags)]
        srv_cmd += ['-extra-tags', str(a.extra_tags)]
    lay = subprocess.run(lay_cmd, capture_output=True, text=True, check=True)
    LAYOUT = json.loads(lay.stdout)
    wjson('layout.json', LAYOUT)
    origin = subprocess.Popen(srv_cmd, stdout=(R/'origin.log').open('w'), stderr=subprocess.STDOUT)
    for _ in range(100):
        try: fetchstats(); break
        except Exception: time.sleep(.1)
    th = threading.Thread(target=sampler, daemon=True)
    try:
        CG = cgroup_dir(a.manager_pid); LOADCG = cgroup_dir(os.getpid())
        MGR = wait_manager()
        wjson('startup.json', dict(ready_seconds=wait_ready(), cache=proc(cache_main()), manager=proc(MGR),
                                   cgroup=str(CG), load_cgroup=str(LOADCG), host=meminfo(), disk_free=disk_free()))
        if FELLOW:
            try: (R/'fellow-tuning.json').write_text(urllib.request.urlopen(f'http://{CACHE}/__fellow_tuning', timeout=10).read().decode())
            except Exception as e: notes.append(dict(step='startup', note='fellow tuning not read', error=repr(e)))
        capture('idle')
        th.start()
        TYPES[a.type]()
        # analyze.py needs a one-second sample after every measured window,
        # and the last window can end a moment before the run does.
        time.sleep(2)
        phase = 'final'
        capture('final')
    except Exception as e:
        fail(phase, 'exception', error=repr(e), traceback=traceback.format_exc())
    finally:
        stop.set()
        if th.is_alive(): th.join(timeout=10)
        origin.terminate()
        if a.race_driver:
            origin.wait(timeout=30)
            races = sorted(f.name for f in list(R.glob('*.stderr'))+[R/'origin.log'] if f.exists() and 'WARNING: DATA RACE' in f.read_text(errors='replace'))
            wjson('race-check.json', dict(files_with_races=races))
            if races: fail('race-check', 'data-race', files=races)
        n = sum(1 for _ in (R/'samples.jsonl').open()) if (R/'samples.jsonl').exists() else 0
        wjson('result.json', dict(ok=not failures and not sampler_errors, failures=failures, notes=notes, drain_timeouts=drain_timeouts,
                                  sampler_errors=sampler_errors[:50], sampler_error_count=len(sampler_errors),
                                  restart_sampler_errors=restart_sampler_errors[:50], restart_sampler_error_count=len(restart_sampler_errors),
                                  samples=n, finished=time.time()))
        log('result', 'ok' if not failures and not sampler_errors else failures or sampler_errors[:3])

main()
sys.exit(0 if not failures and not sampler_errors else 3)
