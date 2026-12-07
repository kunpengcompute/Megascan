#!/usr/bin/env python3
"""Linux integration checks for HASH profiles, bulk tails and alias validation."""
import argparse
import csv
import subprocess
from pathlib import Path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bench', type=Path, required=True)
    p.add_argument('--generator', type=Path, required=True)
    p.add_argument('--workdir', type=Path, required=True)
    p.add_argument('--cpus', default='288,290')
    p.add_argument('--dpdk', action='store_true')
    a = p.parse_args()
    a.workdir.mkdir(parents=True, exist_ok=False)

    def run(cmd, success=True):
        result = subprocess.run(list(map(str, cmd)), stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        if (result.returncode == 0) != success:
            raise RuntimeError('command failed: %s\n%s\n%s' % (cmd, result.stdout, result.stderr))
        return result

    configurations = [(profile, function, 1) for profile in ['mutable', 'legacy', 'sized', 'frozen', 'compact']
                      for function in ['djb2', 'crc']]
    configurations += [('compact', 'crc', n) for n in [2, 7, 32, 64]]
    if a.dpdk:
        configurations += [('dpdk', 'default', n) for n in [1, 2, 7, 32, 64]]
    checks = 0
    for hit in [0, 5000, 10000]:
        rules = a.workdir / ('rules_%d.bin' % hit)
        corpus = a.workdir / ('queries_%d.bin' % hit)
        run([a.generator, '-a', 'hash', '-n', '128', '-q', '67', '-H', str(hit),
             '-t', rules, '-s', corpus])
        for profile, function, batch in configurations:
            output = a.workdir / ('h%d_%s_%s_b%d.csv' % (hit, profile, function, batch))
            command = [a.bench, '-a', 'hash', '-M', 'lookup', '-n', '128', '-t', rules,
                       '-s', corpus, '-p', output, '-T', 'regression', '-R', '2', '-w', '1',
                       '-c', a.cpus, '--hash-batch', str(batch)]
            if profile == 'dpdk':
                command += ['--engine', 'dpdk_hash', '--dpdk-mem-mb', '256']
            else:
                command += ['--ms-hash-profile', profile, '--ms-hash-function', function]
            run(command)
            with output.open(newline='') as f:
                rows = list(csv.DictReader(f))
            if len(rows) != 2:
                raise AssertionError('wrong trial count')
            for r in rows:
                if (r['actual_matches'] != r['expected_hits'] or r['reported_ids'] != r['expected_ids']
                        or 'batch_%d' % batch not in r['engine_config']):
                    raise AssertionError('CSV correctness/configuration mismatch')
            checks += 1
        run([a.bench, '-a', 'hash', '-M', 'lookup', '-n', '128', '-t', rules,
             '-s', corpus, '-p', a.workdir / 'invalid.csv', '-T', 'regression',
             '--ms-hash-profile', 'sized', '--hash-batch', '32'], success=False)
    # Shared scanner changes must preserve AC block and stream semantics.
    rules, corpus = a.workdir / 'ac_rules.txt', a.workdir / 'ac_corpus.bin'
    run([a.generator, '-a', 'ac', '-n', '32', '-q', '67', '-H', '5000', '-t', rules, '-s', corpus])
    run([a.bench, '-a', 'ac', '-M', 'both', '-n', '32', '-t', rules, '-s', corpus,
         '-p', a.workdir / 'ac.csv', '-T', 'regression', '-R', '2', '-w', '1', '-c', a.cpus])
    checks += 1
    print('HASH benchmark integration: PASS (%d cases)' % checks)


if __name__ == '__main__':
    main()
