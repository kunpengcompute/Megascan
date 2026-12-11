#!/usr/bin/env python3
"""Sustained legacy-API HASH comparison on an idle Linux NUMA node.

No system settings or other processes are modified. Each output directory is
new; retries and raw measurements are preserved. Requires numactl and GNU time.
"""
import argparse
import csv
import json
import os
import re
import signal
from pathlib import Path
import statistics
import subprocess
import time

from test_hash_optimization import cpu_list, cpu_sample, digest, loads, now, write_csv


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bench', type=Path, required=True)
    p.add_argument('--library-dir', type=Path, required=True)
    p.add_argument('--baseline-library-dir', type=Path,
                   help='previous chained libms; required except for LF-only comparison suites')
    p.add_argument('--sdk-library-dir', type=Path)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--resume', action='store_true', help='continue the same output directory; require identical plan and binaries')
    p.add_argument('--suite', choices=['pilot', 'full', 'latency', 'scaling', 'defaults', 'readonly', 'lf', 'lf-pilot'], default='full')
    p.add_argument('--modes', choices=['single', 'numa', 'both'], default='both')
    p.add_argument('--node', type=int)
    p.add_argument('--control-cpu', type=int)
    p.add_argument('--seconds', type=float, default=1.0)
    p.add_argument('--trials', type=int, default=10)
    p.add_argument('--warmups', type=int, default=2)
    p.add_argument('--update-pattern', choices=['churn', 'reinsert'], default='churn')
    p.add_argument('--single-queries', type=int, default=8000000)
    p.add_argument('--numa-queries', type=int, default=1000000)
    p.add_argument('--seed', type=int, default=9202026)
    p.add_argument('--min-free-gib', type=float, default=32)
    a = p.parse_args()
    lf_suite=a.suite in ['lf','lf-pilot']
    if not lf_suite and a.baseline_library_dir is None:
        p.error('--baseline-library-dir is required for this suite')
    if (not 0 < a.seconds <= 3600 or a.trials < 1 or a.warmups < 0 or
            min(a.single_queries, a.numa_queries) < 1 or not 0 <= a.seed <= 0xffffffff):
        p.error('invalid duration/count/seed')
    a.output = a.output.resolve()
    if a.resume and not (a.output/'plan.json').is_file():
        p.error('--resume requires an existing plan.json')
    a.output.mkdir(parents=True, exist_ok=a.resume)

    def status(value, **kwargs):
        record = dict(status=value, utc=now(), **kwargs)
        temp = a.output / 'status.tmp'
        temp.write_text(json.dumps(record, indent=2))
        temp.replace(a.output / 'status.json')
        print(json.dumps(record), flush=True)

    active_child = None
    try:
        online = set(cpu_list(Path('/sys/devices/system/cpu/online').read_text()))
        nodes = {int(q.name[4:]): sorted(set(cpu_list((q/'cpulist').read_text())) & online)
                 for q in Path('/sys/devices/system/node').glob('node[0-9]*')}
        first = cpu_sample()
        time.sleep(3)
        last = cpu_sample()

        def free_gib(node):
            line = next(x for x in Path('/sys/devices/system/node/node%d/meminfo' % node).read_text().splitlines() if 'MemFree:' in x)
            return int(line.split()[-2]) / 1024**2

        if a.node is None:
            eligible = [n for n, cs in nodes.items() if free_gib(n) >= a.min_free_gib and
                        statistics.mean(loads(first, last, cs).values()) <= 1.5 and
                        max(loads(first, last, cs).values()) <= 8]
            if not eligible:
                raise RuntimeError('No idle NUMA with enough free memory')
            a.node = min(eligible, key=lambda n: statistics.mean(loads(first, last, nodes[n]).values()))
        if a.node not in nodes:
            raise RuntimeError('Unknown NUMA node')
        node_cpus = nodes[a.node]
        physical = {}
        for cpu in node_cpus:
            siblings = tuple(cpu_list(Path('/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list' % cpu).read_text()))
            physical.setdefault(siblings, cpu)
        representatives = sorted(physical.values())
        if a.control_cpu is None:
            outside = sorted(online - set(node_cpus))
            if not outside:
                raise RuntimeError('A control CPU outside the benchmark NUMA is required')
            a.control_cpu = min(outside, key=lambda cpu: loads(first, last, [cpu])[cpu])
        if a.control_cpu not in online or a.control_cpu in node_cpus:
            raise RuntimeError('Control CPU must be online and outside the selected NUMA')
        os.sched_setaffinity(0, {a.control_cpu})

        libs = {'new': a.library_dir.resolve()}
        if a.baseline_library_dir is not None:libs['baseline']=a.baseline_library_dir.resolve()
        checksums = {str(a.bench.resolve()): digest(a.bench)}
        checksums.update({str(lib/'libms.so'): digest(lib/'libms.so') for lib in libs.values()})
        if lf_suite and a.sdk_library_dir:
            checksums.update({str(p.resolve()):digest(p.resolve()) for p in a.sdk_library_dir.glob('librte_*.so')})

        def environment(profile):
            env = os.environ.copy()
            lib = libs['baseline' if profile.startswith('baseline') else 'new']
            env['LD_LIBRARY_PATH'] = ':'.join([str(lib)] +
                ([str(a.sdk_library_dir.resolve())] if a.sdk_library_dir else []) +
                [env.get('LD_LIBRARY_PATH', '')])
            return env

        for name in libs:
            ldd = subprocess.check_output(['ldd', str(a.bench.resolve())], env=environment(name), text=True)
            (a.output/(name+'_ldd.txt')).write_text(ldd)
            resolved = [line.split()[2] for line in ldd.splitlines() if line.strip().startswith('libms.so => ')]
            if len(resolved) != 1 or Path(resolved[0]).resolve() != (libs[name]/'libms.so').resolve():
                raise RuntimeError('Wrong libms resolved for '+name)

        phases = [('single', representatives[:1]), ('numa', representatives)]
        if a.modes != 'both':
            phases = [x for x in phases if x[0] == a.modes]
        if a.suite == 'scaling':
            phases = [('threads%d' % n, representatives[:n]) for n in [2,4,8,16,32] if n < len(representatives)]
        jobs = []
        for phase, cpus in phases:
            sizes = [5000000,10000000,50000000,90000000] if a.suite in ['full','lf'] else [5000000,90000000]
            if a.suite in ['pilot', 'scaling','lf-pilot']:
                sizes = [5000000]
            for n in sizes:
                if a.suite == 'full':
                    workloads = [(hit,0) for hit in [0,100,500,1000,5000,9000,10000]] + [(5000,2),(5000,20)]
                elif lf_suite:
                    workloads = [(5000,update) for update in [2,20]]
                elif a.suite == 'pilot':
                    workloads = [(5000,update) for update in [0,2,20]]
                elif a.suite == 'latency':
                    workloads = [(5000,2),(5000,20)]
                elif a.suite == 'scaling':
                    workloads = [(5000,2)]
                else:
                    workloads = [(5000,0)]
                for hit, update in workloads:
                    profiles = ['new_crc','baseline_crc','dpdk_crc']
                    if lf_suite:
                        profiles=['new_crc','dpdk_crc','dpdk_lf']
                    if a.suite == 'readonly':
                        profiles = ['new_readonly','dpdk_readonly']
                    elif a.suite == 'defaults':
                        profiles = ['new_default','baseline_default']
                    offset = (len(jobs)//len(profiles)) % len(profiles)
                    profiles = profiles[offset:] + profiles[:offset]
                    for profile in profiles:
                        jobs.append(dict(phase=phase, cpus=cpus, rules=n, hit=hit, update=update, profile=profile,
                                         pool=a.single_queries if len(cpus)==1 else a.numa_queries))
        plan = dict(suite=a.suite, node=a.node, control_cpu=a.control_cpu,
                    physical_cpus=representatives, seconds=a.seconds, trials=a.trials,
                    warmups=a.warmups, seed=a.seed, files=checksums, jobs=jobs,
                    queries='uniform over full rule domain; independent pools per worker',
                    update_pattern=a.update_pattern,
                    mixed='disjoint writer sets; delete/insert pairs; original-domain readers overlap writer keys; churn uses fresh keys')
        plan['driver_sha256']=digest(Path(__file__).resolve())
        if lf_suite:
            plan['qsbr']=dict(policy='read_block_online;offline_before_write_and_wait',dq_size=262144,
                              trigger=1024,max_reclaim=4096,explicit_drain='only after all timed rounds and after restoration')
            plan['timed_hit_alias_validation']='always; identical check for all three engines'
        plan['load_policy']=dict(version='timed_average_v1',mean_busy_pct_max=1.5,
                                 max_cpu_average_busy_pct=8,instantaneous_samples='diagnostic only')
        if a.suite=='latency':
            # 1024 undersamples the low-rate DPDK write path; 128 also keeps
            # sampled reads below the per-worker buffer in these mixed cases.
            plan['latency_sample_every']=128
        summaries, raw = [], []
        if a.resume:
            previous_plan=json.loads((a.output/'plan.json').read_text())
            if previous_plan!=plan:
                raise RuntimeError('Resume rejected: plan, CPU/NUMA, or program/library checksums changed')
            def existing_csv(name):
                path=a.output/name
                if not path.exists():
                    return []
                with path.open(encoding='utf-8-sig',newline='') as stream:
                    return list(csv.DictReader(stream))
            summaries=existing_csv('performance.csv')
            raw=existing_csv('all_raw.csv')
            if len(raw)!=len(summaries)*a.trials or len(summaries)>len(jobs):
                raise RuntimeError('Resume rejected: inconsistent summary/raw checkpoint')
            integers=['rule_count','hit_bps','update_pct','workers','query_pool','seed']
            decimals=['p50_ops_s','min_ops_s','max_ops_s','volatility_pct','p50_read_ops_s','compile_ms','max_rss_mib']
            for index,row in enumerate(summaries):
                for key in integers:row[key]=int(row[key])
                for key in decimals:row[key]=float(row[key])
                job=jobs[index]
                if (row['exec_mode']!=job['phase'] or row['profile']!=job['profile'] or
                    row['rule_count']!=job['rules'] or row['hit_bps']!=job['hit'] or
                    row['update_pct']!=job['update'] or row['workers']!=len(job['cpus']) or
                    row['query_pool']!=job['pool'] or row['seed']!=a.seed or row['correctness']!='PASS'):
                    raise RuntimeError('Resume rejected: checkpoint does not match job order')
            if any(row['errors']!='0' for row in raw):
                raise RuntimeError('Resume rejected: raw results contain correctness errors')
            status('resuming',completed=len(summaries),total_cases=len(jobs))
        else:
            (a.output/'plan.json').write_text(json.dumps(plan, indent=2))
        completed=len(summaries)

        def idle(case):
            deadline = time.monotonic()+900
            while True:
                before = cpu_sample()
                time.sleep(3)
                busy = loads(before,cpu_sample(),node_cpus)
                record = dict(utc=now(),case=case,mean_busy_pct=statistics.mean(busy.values()),
                              max_busy_pct=max(busy.values()),free_gib=free_gib(a.node))
                with (a.output/'idle_checks.jsonl').open('a') as stream:
                    stream.write(json.dumps(record)+'\n')
                if record['mean_busy_pct']<=1.5 and record['max_busy_pct']<=8 and record['free_gib']>=a.min_free_gib:
                    return
                status('waiting_for_idle',case=case,load=record)
                if time.monotonic()>deadline:
                    raise RuntimeError('NUMA remained busy for 15 minutes')
                time.sleep(10)

        for index, job in enumerate(jobs,1):
            if index<=completed:
                continue
            label = '%s_%s_n%d_h%d_u%d' % (job['phase'],job['profile'],job['rules'],job['hit'],job['update'])
            accepted = None
            # Preserve every earlier attempt, including a process interrupted
            # after writing its raw CSV but before accepting a checkpoint.
            attempts=[int(re.search(r'_attempt(\d+)\.command\.json$',q.name).group(1))
                      for q in a.output.glob(label+'_attempt*.command.json')]
            first_attempt=max(attempts,default=0)+1
            for attempt in range(first_attempt,first_attempt+3):
                case = label+'_attempt%d' % attempt
                idle(case)
                status('running',case_index=index,total_cases=len(jobs),case=case)
                output=a.output/(case+'.csv');log=a.output/(case+'.log');resource=a.output/(case+'.time.json')
                profile=job['profile']
                engine='dpdk_hash' if profile.startswith('dpdk') else ('megascan_readonly' if profile=='new_readonly' else 'megascan')
                function='default' if profile.endswith('default') else 'crc'
                concurrency='lf' if profile=='dpdk_lf' else ('readonly' if profile=='dpdk_readonly' else 'rwlock')
                cpus=','.join(map(str,job['cpus']))
                affinity=','.join(map(str,sorted(set(job['cpus']+[a.control_cpu]))))
                command=['/usr/bin/time','-f','{"max_rss_kb":%M,"wall_seconds":%e,"exit_code":%x}','-o',str(resource),
                         'numactl','--all','--physcpubind='+affinity,'--membind='+str(a.node),str(a.bench.resolve()),
                         '--engine',engine,'--function',function,'--concurrency',concurrency,
                         '--revision',profile,'--rules',str(job['rules']),'--queries',str(job['pool']),
                         '--hit-bps',str(job['hit']),'--update-pct',str(job['update']),
                         '--update-pattern',a.update_pattern,
                         '--cpus',cpus,'--control-cpu',str(a.control_cpu),'--seconds',str(a.seconds),
                         '--trials',str(a.trials),'--warmups',str(a.warmups),'--seed',str(a.seed),
                         '--sample','128' if a.suite=='latency' else '0','--csv',str(output)]
                (a.output/(case+'.command.json')).write_text(json.dumps(command,indent=2))
                previous=cpu_sample();unused=sorted(set(node_cpus)-set(job['cpus']));contention=[]
                observed_trials=0
                measured_before=measured_after=None
                measured_start=measured_end=None
                previous_time=time.monotonic()
                started=time.monotonic()
                with log.open('w') as stream:
                    child=subprocess.Popen(command,env=environment(profile),stdout=stream,
                                           stderr=subprocess.STDOUT,start_new_session=True)
                    active_child=child
                    while child.poll() is None:
                        time.sleep(.5)
                        current=cpu_sample()
                        contents=log.read_text(errors='replace')
                        current_trials=0
                        if output.exists():
                            with output.open() as csv_stream:
                                current_trials=max(0,sum(1 for _ in csv_stream)-1)
                        if current_trials>=a.trials and observed_trials<a.trials:
                            current=cpu_sample()
                        # The last raw row is flushed after its timed round.
                        # Include the boundary window conservatively, then stop
                        # sampling: final corpus validation is outside timing.
                        if (unused and '[phase] timed trials start' in contents and
                                observed_trials<a.trials):
                            if measured_before is None:
                                measured_before=previous
                                measured_start=previous_time
                            measured_after=current
                            measured_end=time.monotonic()
                            load=loads(previous,current,unused)
                            contention.append(dict(mean_busy_pct=statistics.mean(load.values()),max_busy_pct=max(load.values()),completed_trials=current_trials))
                        observed_trials=current_trials
                        previous=current
                        previous_time=time.monotonic()
                        if time.monotonic()-started>1200:
                            raise RuntimeError('Own benchmark exceeded 20 minute timeout: '+case)
                    code=child.wait()
                    active_child=None
                (a.output/(case+'.contention.json')).write_text(json.dumps(contention,indent=2))
                if code or '[phase] final validation PASS' not in log.read_text():
                    raise RuntimeError('Benchmark failed: '+str(log))
                with output.open(newline='') as stream:
                    rows=list(csv.DictReader(stream))
                if len(rows)!=a.trials:
                    raise RuntimeError('Wrong number of raw trials')
                for trial,row in enumerate(rows,1):
                    if (None in row or int(row['trial'])!=trial or row['errors']!='0' or
                        int(row['workers'])!=len(job['cpus']) or int(row['rule_count'])!=job['rules'] or
                        int(row['query_pool_per_worker'])!=job['pool'] or
                        row['update_pattern']!=a.update_pattern or
                        int(row['elapsed_ns'])<a.seconds*1e9*.98 or
                        int(row['insert_ops'])!=int(row['delete_ops'])):
                        raise RuntimeError('Raw correctness/metadata mismatch: '+case)
                    if job['update']:
                        if int(row['read_ops'])!=int(row['insert_ops'])*(200//job['update']-2):
                            raise RuntimeError('Wrong mixed operation ratio')
                    elif int(row['insert_ops'])!=0:
                        raise RuntimeError('Unexpected update operations')
                    if profile.startswith('new_') and (row['compact']!='1' or row['readonly']!=str(int(profile=='new_readonly'))):
                        raise RuntimeError('Wrong new backend selected')
                    if profile.startswith('baseline') and row['compact']!='0':
                        raise RuntimeError('Baseline is not the retained chained backend')
                    if profile.startswith('dpdk'):
                        wanted=(32 if len(job['cpus'])==1 else 34) if concurrency=='lf' else (0 if concurrency=='readonly' else (4 if len(job['cpus'])==1 else 6))
                        if int(row['dpdk_flags'])!=wanted or '24.11.0' not in row['engine_version']:
                            raise RuntimeError('DPDK configuration/version mismatch')
                    if profile=='dpdk_lf':
                        if (row['concurrency']!='lf' or row['qsbr_policy']!=plan['qsbr']['policy'] or
                            [int(row[k]) for k in ['qsbr_dq_size','qsbr_trigger','qsbr_reclaim_max']]!=[262144,1024,4096] or
                            int(row['retired_total'])<=0 or int(row['reclaimed_total'])<=0 or
                            int(row['retired_total'])-int(row['reclaimed_total'])!=int(row['pending_retired']) or
                            int(row['pending_retired'])>=262144 or int(row['qsbr_read_sections'])<=0):
                            raise RuntimeError('LF reclamation configuration/accounting mismatch')
                if profile=='dpdk_lf' and len(re.findall(r'\[qsbr\] drain ns=\d+ retired=\d+ reclaimed=\d+ pending=0',log.read_text()))!=2:
                    raise RuntimeError('LF final reclamation drains not verified')
                if measured_before is None or measured_after is None:
                    raise RuntimeError('No CPU load snapshot covering timed trials: '+case)
                measured=loads(measured_before,measured_after,unused)
                runtime_load=dict(policy='timed_average_v1',mean_busy_pct=statistics.mean(measured.values()),
                                  max_cpu_average_busy_pct=max(measured.values()),
                                  sampled_seconds=measured_end-measured_start,cpus=measured)
                (a.output/(case+'.runtime_load.json')).write_text(json.dumps(runtime_load,indent=2))
                if runtime_load['mean_busy_pct']>1.5 or runtime_load['max_cpu_average_busy_pct']>8:
                    status('retrying_contention',case=case,load=runtime_load)
                    continue
                accepted=rows
                break
            if accepted is None:
                raise RuntimeError('Repeated competing load: '+label)
            qps=[float(row['total_ops_s']) for row in accepted]
            resource_data=json.loads(resource.read_text())
            summaries.append(dict(exec_mode=job['phase'],profile=profile,rule_count=job['rules'],hit_bps=job['hit'],
                                  update_pct=job['update'],workers=len(job['cpus']),query_pool=job['pool'],seed=a.seed,
                                  update_pattern=a.update_pattern,
                                  p50_ops_s=statistics.median(qps),min_ops_s=min(qps),max_ops_s=max(qps),
                                  volatility_pct=100*(max(qps)-min(qps))/statistics.median(qps),
                                  p50_read_ops_s=statistics.median(float(row['read_ops_s']) for row in accepted),
                                  compile_ms=float(accepted[0]['compile_ns'])/1e6,
                                  max_rss_mib=resource_data['max_rss_kb']/1024,
                                  capacity=accepted[-1]['capacity'],hash_function=accepted[0]['hash_function_actual'],
                                  dpdk_flags=accepted[0]['dpdk_flags'],correctness='PASS',
                                  max_round_end_pending=max(int(row.get('pending_retired',0)) for row in accepted),
                                  reclaimed_in_round_median=statistics.median(int(row.get('reclaimed_in_round',0)) for row in accepted),
                                  retired_total=int(accepted[-1].get('retired_total',0)),
                                  reclaimed_total=int(accepted[-1].get('reclaimed_total',0))))
            raw.extend(dict(row,exec_mode=job['phase'],profile=profile) for row in accepted)
            write_csv(a.output/'performance.csv',summaries);write_csv(a.output/'all_raw.csv',raw)
            pairs=[]
            for row in summaries:
                if row['profile'] not in ['new_crc','new_default','new_readonly']:
                    continue
                references=(['dpdk_crc','dpdk_lf'] if lf_suite else ['baseline_crc','dpdk_crc']) if row['profile']=='new_crc' else (
                    ['baseline_default'] if row['profile']=='new_default' else ['dpdk_readonly'])
                for reference in references:
                    ref=next((x for x in summaries if x['profile']==reference and
                              all(x[k]==row[k] for k in ['exec_mode','rule_count','hit_bps','update_pct'])),None)
                    if ref:
                        pairs.append(dict(exec_mode=row['exec_mode'],rule_count=row['rule_count'],hit_bps=row['hit_bps'],
                                          update_pct=row['update_pct'],workers=row['workers'],reference=reference,
                                          new_ops_s=row['p50_ops_s'],reference_ops_s=ref['p50_ops_s'],
                                          new_over_reference=row['p50_ops_s']/ref['p50_ops_s']))
            write_csv(a.output/'comparison.csv',pairs)
            status('case_complete',completed=index,total_cases=len(jobs),last_case=case,p50_ops_s=statistics.median(qps))
        for path,expected in checksums.items():
            if digest(Path(path))!=expected:
                raise RuntimeError('Measured program/library changed: '+path)
        status('complete',completed=len(jobs),raw_trials=len(raw),correctness='PASS')
    except BaseException as error:
        if active_child is not None and active_child.poll() is None:
            os.killpg(active_child.pid,signal.SIGTERM)
            try:
                active_child.wait(timeout=30)
            except subprocess.TimeoutExpired:
                os.killpg(active_child.pid,signal.SIGKILL)
                active_child.wait()
        status('failed',error=repr(error))
        raise


if __name__=='__main__':
    main()
