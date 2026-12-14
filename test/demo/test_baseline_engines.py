#!/usr/bin/env python3
"""Integration checks against real demo/benchmark binaries and generated corpus.

Run on Linux after building megascan_demo. Optional engines are exercised when
built; --require-engine makes absence an error for dependency-enabled CI jobs.
No performance thresholds are asserted.
"""
import argparse
import csv
import os
import pathlib
import subprocess
import tempfile


def run(command, success=True):
    result = subprocess.run([str(value) for value in command], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if (result.returncode == 0) != success:
        raise AssertionError("command status mismatch: {}\n{}\n{}".format(
            command, result.stdout, result.stderr))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--demo", required=True, type=pathlib.Path)
    parser.add_argument("--require-engine", action="append", default=[],
                        choices=["dpdk_hash", "daachorse"])
    options = parser.parse_args()
    demo = options.demo.resolve()
    inventory = run([demo, "benchmark", "--list-engines"]).stdout
    available = [name for name in ["megascan", "dpdk_hash", "daachorse"]
                 if name + ": available" in inventory]
    assert "megascan" in available
    for name in options.require_engine:
        assert name in available, "required engine not built: " + name
    help_text = run([demo, "benchmark", "--help"])
    assert "--engine" in help_text.stdout + help_text.stderr

    with tempfile.TemporaryDirectory(prefix="megascan-engines-") as directory:
        root = pathlib.Path(directory)
        checks = 0
        for bps in [0, 5000, 10000]:
            for workload in ["hash", "ac", "accombo"]:
                rules = root / (workload + "_rules_" + str(bps))
                corpus = root / (workload + "_corpus_" + str(bps))
                generate = [demo, "generate-data", "-a", workload, "-n", 100,
                            "-q", 64, "-H", bps, "-t", rules, "-s", corpus]
                if workload == "accombo":
                    generate += ["-c", 10]
                run(generate)
                algorithms = [workload] if workload != "accombo" else ["accombo", "ac_on_combo"]
                for algorithm in algorithms:
                    for engine in available:
                        if engine == "dpdk_hash" and algorithm != "hash":
                            continue
                        if engine == "daachorse" and algorithm not in ["ac", "ac_on_combo"]:
                            continue
                        prefilters = ["true", "false"] if engine == "daachorse" else ["true"]
                        for prefilter in prefilters:
                            output = root / ("{}_{}_{}_{}.csv".format(engine, algorithm, bps, prefilter))
                            command = [demo, "benchmark", "--engine", engine,
                                       "--dpdk-mem-mb", 128, "--daac-prefilter", prefilter,
                                       "-a", algorithm, "-M", "lookup" if workload == "hash" else "both",
                                       "-n", 100, "-t", rules, "-s", corpus,
                                       "-p", output, "-T", "integration", "-R", 2, "-w", 1]
                            run(command)
                            with output.open(newline="") as stream:
                                rows = list(csv.DictReader(stream))
                            assert len(rows) == (2 if workload == "hash" else 4)
                            for row in rows:
                                assert row["engine"] == engine
                                assert row["algorithm"] == algorithm
                                assert int(row["query_count"]) == 64
                                assert int(row["actual_matches"]) == int(row["expected_hits"])
                                assert int(row["reported_ids"]) == int(row["expected_ids"])
                                assert int(row["total_bytes"]) == 64 * int(row["payload_size"])
                                expected_matches = 64 if algorithm == "ac_on_combo" else 64 * bps // 10000
                                assert int(row["actual_matches"]) == expected_matches
                                assert int(row["reported_ids"]) == (128 if algorithm == "ac_on_combo" else expected_matches)
                                assert row["engine_config"] and row["engine_version"]
                            checks += 1

        for engine, algorithm, mode in [("dpdk_hash", "ac", "block"),
                                         ("daachorse", "accombo", "block")]:
            result = run([demo, "benchmark", "--engine", engine, "-a", algorithm,
                          "-M", mode, "-n", 100, "-t", "missing", "-s", "missing",
                          "-p", root / "unsupported.csv", "-T", "integration"], success=False)
            assert "does not support" in result.stderr
        for engine in set(["dpdk_hash", "daachorse"]) - set(available):
            algorithm = "hash" if engine == "dpdk_hash" else "ac"
            result = run([demo, "benchmark", "--engine", engine, "-a", algorithm,
                          "-M", "lookup" if algorithm == "hash" else "block", "-n", 100,
                          "-t", "missing", "-s", "missing", "-p", root / "unbuilt.csv",
                          "-T", "integration"], success=False)
            assert "not built" in result.stderr

        # A previous raw schema must not be silently corrupted by new columns.
        legacy = root / "legacy.csv"
        legacy.write_text("machine,algorithm\n")
        rejected = run([demo, "benchmark", "-a", "ac_on_combo", "-M", "block",
                        "-n", 100, "-t", rules, "-s", corpus, "-p", legacy,
                        "-T", "integration", "-R", 1, "-w", 0], success=False)
        assert "CSV schema mismatch" in rejected.stderr
        assert legacy.read_text() == "machine,algorithm\n"

        # Shared immutable database, independent per-worker stream/dedup state.
        cpus = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else []
        if len(cpus) >= 2:
            for engine in [name for name in available if name != "dpdk_hash"]:
                output = root / (engine + "_two_workers.csv")
                run([demo, "benchmark", "--engine", engine, "-a", "ac_on_combo",
                     "-M", "both", "-n", 100, "-t", rules, "-s", corpus,
                     "-p", output, "-T", "integration", "-R", 1, "-w", 0,
                     "-c", ",".join(str(cpu) for cpu in cpus[:2])])
                with output.open(newline="") as stream:
                    rows = list(csv.DictReader(stream))
                assert len(rows) == 2
                for row in rows:
                    assert row["workers"] == "2"
                    assert int(row["query_count"]) == 128
                    assert int(row["actual_matches"]) == 128
                    assert int(row["reported_ids"]) == 256
    print("PASS: {} generated-data engine cases; engines={}".format(checks, ",".join(available)))


if __name__ == "__main__":
    main()
