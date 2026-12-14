#!/usr/bin/env python3
"""Linux HASH optimization benchmark: idle NUMA, immutable inputs, raw evidence.

Example: python3 test/script/test_hash_optimization.py --bench build/bin/bench_920hg
  --library-dir output/lib --data /path/to/hash_data --output results/new_run
  --node 3 --control-cpu 286 --suite full
No system settings or other processes are modified. Output must be new.
"""
import argparse
import csv
import datetime
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
import time


def cpu_list(text):
    values = set()
    for part in text.strip().split(','):
        if not part:
            continue
        lo, sep, hi = part.partition('-')
        values.update(range(int(lo), int(hi) + 1) if sep else [int(lo)])
    return sorted(values)


def now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def write_csv(path, rows):
    if not rows:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    temp = path.with_suffix('.tmp')
    with temp.open('w', encoding='utf-8-sig', newline='') as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)
    temp.replace(path)


def cpu_sample():
    d = {}
    for line in Path('/proc/stat').read_text().splitlines():
        key, *fields = line.split()
        if key.startswith('cpu') and key[3:].isdigit():
            v = list(map(int, fields))
            d[int(key[3:])] = (sum(v[:8]), v[3] + v[4])
    return d


def loads(a, b, cpus):
    return {c: 100 * (1 - (b[c][1] - a[c][1]) / (b[c][0] - a[c][0]))
            if b[c][0] > a[c][0] else 0 for c in cpus}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bench', type=Path, required=True)
    p.add_argument('--library-dir', type=Path, required=True)
    p.add_argument('--original-bench', type=Path)
    p.add_argument('--original-library-dir', type=Path)
    p.add_argument('--data', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--node', type=int)
    p.add_argument('--control-cpu', type=int)
    p.add_argument('--suite', choices=['pilot', 'ablation', 'full', 'anchors'], default='full')
    p.add_argument('--modes', choices=['single', 'numa', 'both'], default='both')
    p.add_argument('--trials', type=int, default=10)
    p.add_argument('--warmups', type=int, default=32)
    p.add_argument('--dpdk-mem-mb', type=int, default=8192)
    p.add_argument('--machine', default='950')
    p.add_argument('--min-free-gib', type=float, default=32,
                   help='required free node memory before starting (default: 32)')
    a = p.parse_args()
    if a.trials < 1 or a.warmups < 0:
        p.error('invalid trial/warmup count')
    a.output = a.output.resolve()
    a.output.mkdir(parents=True, exist_ok=False)

    def status(state, **kw):
        record = dict(status=state, utc=now(), **kw)
        temp = a.output / 'status.tmp'
        temp.write_text(json.dumps(record, indent=2))
        temp.replace(a.output / 'status.json')
        print(json.dumps(record), flush=True)

    try:
        online = set(cpu_list(Path('/sys/devices/system/cpu/online').read_text()))
        nodes = {}
        for path in Path('/sys/devices/system/node').glob('node[0-9]*'):
            nodes[int(path.name[4:])] = sorted(set(cpu_list((path / 'cpulist').read_text())) & online)
        first = cpu_sample()
        time.sleep(3)
        last = cpu_sample()
        node_load = {n: loads(first, last, cs) for n, cs in nodes.items()}
        node_free = {}
        for n in nodes:
            line = next(x for x in Path('/sys/devices/system/node/node%d/meminfo' % n).read_text().splitlines() if 'MemFree:' in x)
            node_free[n] = int(line.split()[-2]) / (1024 * 1024)
        if a.node is None:
            eligible = [n for n, v in node_load.items()
                        if statistics.mean(v.values()) <= 1.5 and max(v.values()) <= 8
                        and node_free[n] >= a.min_free_gib]
            if not eligible:
                raise RuntimeError('No idle NUMA node; rerun later or specify a node to wait for')
            a.node = min(eligible, key=lambda n: statistics.mean(node_load[n].values()))
        node_cpus = nodes[a.node]
        if node_free[a.node] < a.min_free_gib:
            raise RuntimeError('Selected NUMA lacks required free memory')
        representatives = {}
        for c in node_cpus:
            siblings = tuple(cpu_list(Path('/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list' % c).read_text()))
            representatives.setdefault(siblings, c)
        numa_cpus = sorted(representatives.values())
        if a.control_cpu is None:
            outside = sorted(online - set(node_cpus))
            if not outside:
                raise RuntimeError('A separate control CPU is required')
            a.control_cpu = min(outside, key=lambda c: loads(first, last, [c])[c])
        if a.control_cpu in node_cpus:
            raise RuntimeError('Control CPU must be outside the benchmark NUMA')
        os.sched_setaffinity(0, {a.control_cpu})
        phases = [('single', [numa_cpus[0]]), ('numa', numa_cpus)]
        if a.modes != 'both':
            phases = [x for x in phases if x[0] == a.modes]
        profiles = {
            'chain_djb2': ('megascan', 'legacy', 'djb2', 1),
            'chain_crc': ('megascan', 'legacy', 'crc', 1),
            'sized_djb2': ('megascan', 'sized', 'djb2', 1),
            'frozen_djb2': ('megascan', 'frozen', 'djb2', 1),
            'compact_djb2': ('megascan', 'compact', 'djb2', 1),
            'compact_crc': ('megascan', 'compact', 'crc', 1),
            'dpdk_scalar': ('dpdk_hash', None, None, 1),
            'compact_bulk32': ('megascan', 'compact', 'crc', 32),
            'dpdk_bulk32': ('dpdk_hash', None, None, 32),
            'original': ('megascan', None, None, 1),
        }
        jobs = []
        for phase, cpus in phases:
            sizes = [5000000, 10000000, 50000000, 90000000] if a.suite == 'full' else [5000000, 90000000]
            if a.suite == 'ablation':
                sizes = [90000000]
            hits = [100, 500, 1000, 5000, 9000, 10000] if a.suite == 'full' else [100, 10000]
            if a.suite in ['anchors', 'ablation']:
                hits = [100]
            for size in sizes:
                for hit in hits:
                    if a.suite == 'anchors':
                        selected = ['original', 'dpdk_scalar']
                    elif a.suite == 'full':
                        selected = ['compact_crc', 'dpdk_scalar', 'compact_bulk32', 'dpdk_bulk32']
                    elif a.suite == 'ablation':
                        selected = ['sized_djb2', 'frozen_djb2', 'compact_djb2', 'compact_crc', 'dpdk_scalar']
                    else:
                        selected = list(profiles)[:-1] if size == 5000000 else [
                            'compact_crc', 'dpdk_scalar', 'compact_bulk32', 'dpdk_bulk32']
                    # Rotate ordering; never pick the fastest run after observing it.
                    offset = (len(jobs) // max(1, len(selected))) % len(selected)
                    selected = selected[offset:] + selected[:offset]
                    jobs.extend(dict(phase=phase, cpus=cpus, size=size, hit=hit, profile=x) for x in selected)
        if a.suite == 'anchors' and (not a.original_bench or not a.original_library_dir):
            raise RuntimeError('anchors requires original benchmark and library directory')
        inputs = [a.data / 'shared/hash_90000000_rules.bin'] + [
            a.data / ('shared/hash_q200000_h%d.bin' % h) for h in sorted({j['hit'] for j in jobs})]
        input_hashes = {str(x.resolve()): digest(x) for x in inputs}
        plan = dict(suite=a.suite, node=a.node, control_cpu=a.control_cpu, numa_cpus=numa_cpus,
                    single_cpu=numa_cpus[0], trials=a.trials, warmups=a.warmups,
                    benchmark=str(a.bench.resolve()), benchmark_sha256=digest(a.bench),
                    library_sha256=digest(a.library_dir / 'libms.so'),
                    inputs=input_hashes, profiles=profiles, jobs=jobs)
        (a.output / 'plan.json').write_text(json.dumps(plan, indent=2))
        raw = []
        summaries = []

        def idle_guard(case):
            deadline = time.monotonic() + 900
            while True:
                before = cpu_sample()
                time.sleep(3)
                v = loads(before, cpu_sample(), node_cpus)
                record = dict(utc=now(), case=case, mean_busy_pct=statistics.mean(v.values()),
                              max_busy_pct=max(v.values()))
                with (a.output / 'idle_checks.jsonl').open('a') as f:
                    f.write(json.dumps(record) + '\n')
                if record['mean_busy_pct'] <= 1.5 and record['max_busy_pct'] <= 8:
                    return
                status('waiting_for_idle', case=case, load=record)
                if time.monotonic() > deadline:
                    raise RuntimeError('Selected NUMA remained busy for 15 minutes')
                time.sleep(10)

        for index, job in enumerate(jobs, 1):
            engine, profile, function, batch = profiles[job['profile']]
            label = '%s_%s_n%d_h%d' % (job['phase'], job['profile'], job['size'], job['hit'])
            accepted = None
            for attempt in range(1, 4):
                case = label + '_attempt%d' % attempt
                idle_guard(case)
                csvpath = a.output / (case + '.csv')
                logpath = a.output / (case + '.log')
                timepath = a.output / (case + '.time.json')
                bench = a.original_bench if job['profile'] == 'original' else a.bench
                lib = a.original_library_dir if job['profile'] == 'original' else a.library_dir
                env = os.environ.copy()
                env['LD_LIBRARY_PATH'] = str(lib.resolve()) + ':' + env.get('LD_LIBRARY_PATH', '')
                cpus = ','.join(map(str, job['cpus']))
                command = ['/usr/bin/time', '-f', '{"max_rss_kb":%M,"wall_seconds":%e,"exit_code":%x}',
                           '-o', str(timepath), 'numactl', '--all', '--physcpubind=' + cpus,
                           '--membind=' + str(a.node), str(bench.resolve()), '--engine', engine,
                           '--dpdk-mem-mb', str(a.dpdk_mem_mb), '--dpdk-hash-function', 'default',
                           '-a', 'hash', '-M', 'lookup', '-n', str(job['size']),
                           '-t', str(inputs[0].resolve()), '-s', str((a.data / ('shared/hash_q200000_h%d.bin' % job['hit'])).resolve()),
                           '-p', str(csvpath), '-T', a.machine, '-R', str(a.trials), '-w', str(a.warmups), '-c', cpus]
                if job['profile'] != 'original':
                    command += ['--hash-batch', str(batch)]
                if profile:
                    command += ['--ms-hash-profile', profile, '--ms-hash-function', function]
                status('running', case_index=index, total_cases=len(jobs), case=case)
                (a.output / (case + '.command.json')).write_text(json.dumps(command, indent=2))
                previous = cpu_sample()
                unused = sorted(set(node_cpus) - set(job['cpus']))
                competing = []
                with logpath.open('w') as log:
                    child = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
                    while child.poll() is None:
                        time.sleep(1)
                        current = cpu_sample()
                        if unused:
                            busy = loads(previous, current, unused)
                            csv_finished = csvpath.exists() and len(csvpath.read_text().splitlines()) >= a.trials + 1
                            if not csv_finished and '[phase] timed trials start' in logpath.read_text(errors='replace'):
                                competing.append(dict(mean_busy_pct=statistics.mean(busy.values()), max_busy_pct=max(busy.values())))
                        previous = current
                    code = child.wait()
                (a.output / (case + '.contention.json')).write_text(json.dumps(competing, indent=2))
                if code:
                    raise RuntimeError('Benchmark failed: ' + str(logpath))
                with csvpath.open(encoding='utf-8-sig', newline='') as f:
                    rows = list(csv.DictReader(f))
                if len(rows) != a.trials:
                    raise RuntimeError('Wrong number of trials: ' + case)
                for trial, r in enumerate(rows, 1):
                    checks = [int(r['trial']) == trial, r['engine'] == engine, r['algorithm'] == 'hash',
                              r['mode'] == 'lookup', int(r['rule_count']) == job['size'],
                              int(r['workers']) == len(job['cpus']), r['cpu_list'] == cpus,
                              int(r['query_count']) == 200000 * len(job['cpus']),
                              int(r['expected_hits']) == 20 * job['hit'] * len(job['cpus']),
                              r['actual_matches'] == r['expected_hits'], r['reported_ids'] == r['expected_ids'],
                              int(r['warmups']) == a.warmups]
                    if job['profile'] != 'original':
                        checks.append('batch_%d' % batch in r['engine_config'])
                    if not all(checks):
                        raise RuntimeError('Correctness/metadata mismatch: ' + case)
                if sum(x['mean_busy_pct'] > 3 or x['max_busy_pct'] > 30 for x in competing) >= 2:
                    status('retrying_contention', case=case)
                    continue
                accepted = rows
                break
            if accepted is None:
                raise RuntimeError('Repeated competing load: ' + label)
            qps = [float(x['query_ops']) for x in accepted]
            resource = json.loads(timepath.read_text())
            summaries.append(dict(exec_mode=job['phase'], profile=job['profile'], engine=engine,
                                  rule_count=job['size'], hit_bps=job['hit'], batch=batch,
                                  workers=len(job['cpus']), trials=len(accepted), p50_qps=statistics.median(qps),
                                  min_qps=min(qps), max_qps=max(qps),
                                  volatility_pct=100*(max(qps)-min(qps))/statistics.median(qps),
                                  compile_ms=float(accepted[0]['compile_ns'])/1e6,
                                  max_rss_mib=resource['max_rss_kb']/1024,
                                  engine_config=accepted[0]['engine_config'], correctness='PASS'))
            raw.extend(dict(x, exec_mode=job['phase'], profile=job['profile']) for x in accepted)
            write_csv(a.output / 'all_raw.csv', raw)
            write_csv(a.output / 'performance.csv', summaries)
            pairs = []
            for r in summaries:
                if r['profile'] not in ['compact_crc', 'compact_bulk32']:
                    continue
                ref = 'dpdk_scalar' if r['batch'] == 1 else 'dpdk_bulk32'
                d = next((v for v in summaries if v['exec_mode'] == r['exec_mode'] and
                          v['rule_count'] == r['rule_count'] and v['hit_bps'] == r['hit_bps'] and v['profile'] == ref), None)
                if d:
                    pairs.append(dict(exec_mode=r['exec_mode'], rule_count=r['rule_count'], hit_bps=r['hit_bps'], batch=r['batch'],
                                      workers=r['workers'], megascan_qps=r['p50_qps'], dpdk_qps=d['p50_qps'],
                                      megascan_over_dpdk=r['p50_qps']/d['p50_qps'],
                                      megascan_peak_rss_mib=r['max_rss_mib'], dpdk_peak_rss_mib=d['max_rss_mib']))
            write_csv(a.output / 'comparison.csv', pairs)
            status('case_complete', completed=index, total_cases=len(jobs), last_case=case, p50_qps=statistics.median(qps))
        for path, expected in input_hashes.items():
            if digest(Path(path)) != expected:
                raise RuntimeError('Input changed: ' + path)
        if digest(a.bench) != plan['benchmark_sha256'] or digest(a.library_dir/'libms.so') != plan['library_sha256']:
            raise RuntimeError('Benchmark/library changed during run')
        status('complete', completed=len(jobs), total_cases=len(jobs), raw_trials=len(raw), correctness='PASS')
    except BaseException as e:
        status('failed', error=repr(e))
        raise


if __name__ == '__main__':
    main()
