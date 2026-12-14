#!/usr/bin/env python3
"""Exercise sustained HASH benchmark contracts; not a performance measurement."""
import argparse
import csv
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bench', type=Path, required=True)
    parser.add_argument('--workdir', type=Path, required=True)
    parser.add_argument('--cpus', default='284,286')
    parser.add_argument('--dpdk', action='store_true')
    args = parser.parse_args()
    args.workdir.mkdir(parents=True, exist_ok=False)
    cpus = args.cpus.split(',')
    engines = [('megascan','rwlock')] + ([('dpdk_hash','rwlock'),('dpdk_hash','lf')] if args.dpdk else [])
    cases = 0
    for workers in [1, len(cpus)]:
        for engine,concurrency in engines:
            for function in ['crc', 'djb2']:
                for update in [0, 2, 20]:
                    for hit in [0, 10000]:
                        label = '%s_%s_%s_w%d_u%d_h%d' % (engine, concurrency, function, workers, update, hit)
                        output = args.workdir / (label + '.csv')
                        command = [str(args.bench), '--engine', engine, '--function', function,
                                   '--concurrency',concurrency,
                                   '--rules', '256', '--queries', '67', '--hit-bps', str(hit),
                                   '--update-pct', str(update), '--cpus', ','.join(cpus[:workers]),
                                   '--seconds', '.02', '--trials', '2', '--warmups', '1',
                                   '--sample', '16', '--csv', str(output)]
                        result = subprocess.run(command, capture_output=True, text=True)
                        (args.workdir / (label + '.log')).write_text(result.stderr)
                        if result.returncode or '[phase] final validation PASS' not in result.stderr:
                            raise RuntimeError(label + '\n' + result.stderr)
                        with output.open(newline='') as stream:
                            rows = list(csv.DictReader(stream))
                        assert len(rows) == 2
                        for row in rows:
                            assert None not in row and row['errors'] == '0'
                            assert int(row['workers']) == workers and int(row['elapsed_ns']) >= 18000000
                            reads, inserts, deletes = (int(row[k]) for k in ['read_ops', 'insert_ops', 'delete_ops'])
                            assert reads > 0 and inserts == deletes
                            if update:
                                assert inserts > 0 and reads == inserts * (200 // update - 2)
                            else:
                                assert inserts == 0
                                assert int(row['read_hits']) == (reads if hit else 0)
                            assert int(row['read_samples']) > 0
                            assert row['update_pattern'] == 'churn'
                            assert int(row['read_p99_ns']) >= int(row['read_p50_ns']) > 0
                            if engine == 'dpdk_hash':
                                expected=(32 if workers==1 else 34) if concurrency=='lf' else (4 if workers==1 else 6)
                                assert int(row['dpdk_flags'])==expected
                                if concurrency=='lf':
                                    assert int(row['qsbr_read_sections'])>0
                                    assert int(row['retired_total'])-int(row['reclaimed_total'])==int(row['pending_retired'])
                                    assert result.stderr.count('[qsbr] drain ')==2
                            else:
                                assert row['compact'] == '1' and row['readonly'] == '0'
                        cases += 1
    for workers in [1, len(cpus)]:
        for engine,concurrency in engines:
            label = '%s_%s_reinsert_w%d' % (engine, concurrency, workers)
            output = args.workdir / (label + '.csv')
            result = subprocess.run([str(args.bench), '--engine', engine,
                '--concurrency',concurrency,
                '--function', 'crc', '--rules', '256', '--queries', '67',
                '--update-pct', '20', '--update-pattern', 'reinsert',
                '--cpus', ','.join(cpus[:workers]), '--seconds', '.02',
                '--trials', '1', '--warmups', '0', '--csv', str(output)],
                capture_output=True, text=True)
            (args.workdir / (label + '.log')).write_text(result.stderr)
            assert result.returncode == 0 and '[phase] final validation PASS' in result.stderr
            with output.open(newline='') as stream:
                row = next(csv.DictReader(stream))
            assert row['errors'] == '0' and row['update_pattern'] == 'reinsert'
            assert int(row['insert_ops']) == int(row['delete_ops']) > 0
            assert int(row['read_ops']) == int(row['insert_ops']) * 8
            cases += 1
    if args.dpdk:
        for workers in [1,len(cpus)]:
            label='lf_recycling_w%d'%workers
            output=args.workdir/(label+'.csv')
            result=subprocess.run([str(args.bench),'--engine','dpdk_hash','--concurrency','lf',
                '--function','crc','--rules','4096','--queries','4093','--update-pct','20',
                '--cpus',','.join(cpus[:workers]),'--seconds','3','--trials','2','--warmups','1',
                '--qsbr-dq-size','4096','--qsbr-trigger','64','--qsbr-reclaim-max','512',
                '--csv',str(output)],capture_output=True,text=True)
            (args.workdir/(label+'.log')).write_text(result.stderr)
            assert result.returncode==0 and '[phase] final validation PASS' in result.stderr,result.stderr
            with output.open(newline='') as stream:rows=list(csv.DictReader(stream))
            assert int(rows[-1]['retired_total'])>2*int(rows[-1]['dpdk_max_key_id'])
            assert all(int(x['reclaimed_in_round'])>0 and int(x['pending_retired'])<4096 for x in rows)
            assert result.stderr.count('[qsbr] drain ')==2
            cases+=1
    readonly = args.workdir / 'readonly.csv'
    base = [str(args.bench), '--engine', 'megascan_readonly', '--rules', '256',
            '--queries', '67', '--cpus', cpus[0], '--seconds', '.02', '--trials', '1',
            '--warmups', '0', '--csv', str(readonly)]
    subprocess.run(base, check=True, capture_output=True, text=True)
    with readonly.open(newline='') as stream:
        row = next(csv.DictReader(stream))
    assert row['compact'] == '1' and row['readonly'] == '1'
    assert subprocess.run(base, capture_output=True).returncode != 0  # never append/overwrite
    invalid = base[:-2] + ['--csv', str(args.workdir / 'invalid.csv')]
    for more in [['--update-pct', '2'], ['--hit-bps', '10001'], ['--update-pct', '3'],
                 ['--cpus', cpus[0] + ',' + cpus[0]], ['--seconds', 'nan'],
                 ['--update-pattern', 'invalid'],['--concurrency','lf'],
                 ['--qsbr-dq-size','15'],['--qsbr-trigger','262144'],['--qsbr-reclaim-max','0']]:
        assert subprocess.run(invalid + more, capture_output=True).returncode != 0
    print('Mutable HASH benchmark integration: PASS (%d workloads + CLI contracts)' % (cases + 1))


if __name__ == '__main__':
    main()
