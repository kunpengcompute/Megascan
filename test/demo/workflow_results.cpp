/* Native CSV summarization for the 920hg workflow. */
#include "workflow_results.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {
using Row = std::map<std::string, std::string>;

static std::vector<std::string> parse_csv_line(const std::string &line)
{
    std::vector<std::string> fields;
    std::string value;
    bool quoted = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (quoted && c == '"' && i + 1 < line.size() && line[i + 1] == '"') {
            value += '"';
            i++;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            fields.push_back(value);
            value.clear();
        } else {
            value += c;
        }
    }
    fields.push_back(value);
    return fields;
}

static std::vector<Row> read_csv(const std::string &path)
{
    std::ifstream input(path);
    std::vector<Row> rows;
    std::string line;
    if (!std::getline(input, line)) return rows;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.compare(0, 3, "\xef\xbb\xbf") == 0) line.erase(0, 3);
    std::vector<std::string> header = parse_csv_line(line);
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> values = parse_csv_line(line);
        if (values.size() != header.size()) continue;
        Row row;
        for (size_t i = 0; i < header.size(); i++) row[header[i]] = values[i];
        // Files produced before engine adapters are Megascan results.
        const std::vector<std::pair<std::string, std::string>> defaults = {
            {"engine", "megascan"}, {"engine_version", "unknown"},
            {"engine_config", "default"}, {"dpdk_mem_mb", "0"},
            {"runtime_init_ns", "0"}, {"workers", "1"}, {"cpu_list", "inherited"}};
        for (const auto &value : defaults) {
            if (!row.count(value.first) || row[value.first].empty()) row[value.first] = value.second;
        }
        rows.push_back(row);
    }
    return rows;
}

static std::string quoted(const std::string &value)
{
    if (value.find_first_of(",\"\n") == std::string::npos) return value;
    std::string result = "\"";
    for (char c : value) result += c == '"' ? "\"\"" : std::string(1, c);
    return result + "\"";
}

static int write_csv(const std::string &path, const std::vector<std::string> &fields,
                     const std::vector<Row> &rows)
{
    std::ofstream output(path);
    if (!output) return 1;
    for (size_t i = 0; i < fields.size(); i++) output << (i ? "," : "") << fields[i];
    output << '\n';
    for (const Row &row : rows) {
        for (size_t i = 0; i < fields.size(); i++) {
            auto found = row.find(fields[i]);
            output << (i ? "," : "") << quoted(found == row.end() ? "" : found->second);
        }
        output << '\n';
    }
    return 0;
}

static std::string key_of(const Row &row, const std::vector<std::string> &fields)
{
    std::string key;
    for (const std::string &field : fields) key += row.at(field) + '\x1f';
    return key;
}

static double number(const Row &row, const std::string &field)
{
    return std::strtod(row.at(field).c_str(), nullptr);
}

static std::string fixed(double value, int precision)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(precision) << value;
    return out.str();
}

static double median(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    size_t middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2.0;
}

static double percentile(std::vector<double> values, double quantile)
{
    std::sort(values.begin(), values.end());
    if (values.empty()) return 0.0;
    double position = quantile * (values.size() - 1u);
    size_t lower = static_cast<size_t>(position);
    size_t upper = std::min(lower + 1u, values.size() - 1u);
    double fraction = position - lower;
    return values[lower] + (values[upper] - values[lower]) * fraction;
}

static std::map<std::string, std::string> read_env(const std::string &path)
{
    std::ifstream input(path);
    std::map<std::string, std::string> values;
    std::string line;
    while (std::getline(input, line)) {
        size_t separator = line.find('=');
        if (separator != std::string::npos && separator > 0)
            values.emplace(line.substr(0, separator), line.substr(separator + 1));
    }
    return values;
}

static std::vector<Row> pair_algorithms(const std::vector<Row> &summary,
                                        const std::string &left_name,
                                        const std::string &right_name,
                                        const std::vector<std::string> &fields,
                                        const std::string &left_prefix,
                                        const std::string &right_prefix)
{
    const std::vector<std::string> key_fields = {"machine", "mode", "rule_count",
        "query_count", "payload_size", "configured_hit_rate", "engine",
        "engine_version", "engine_config", "dpdk_mem_mb", "workers", "cpu_list"};
    std::map<std::string, std::map<std::string, Row>> groups;
    for (const Row &row : summary) {
        if (row.at("algorithm") == left_name || row.at("algorithm") == right_name)
            groups[key_of(row, key_fields)][row.at("algorithm")] = row;
    }
    std::vector<Row> output;
    for (const auto &group : groups) {
        if (!group.second.count(left_name) || !group.second.count(right_name)) continue;
        const Row &left = group.second.at(left_name);
        const Row &right = group.second.at(right_name);
        Row row;
        for (const std::string &field : key_fields) row[field] = left.at(field);
        double lops = number(left, "query_ops_p50"), rops = number(right, "query_ops_p50");
        double lgib = number(left, "throughput_gib_s_p50"), rgib = number(right, "throughput_gib_s_p50");
        double lcompile = number(left, "compile_ns_p50"), rcompile = number(right, "compile_ns_p50");
        row[left_prefix + "_query_ops_p50"] = fixed(lops, 2);
        row[right_prefix + "_query_ops_p50"] = fixed(rops, 2);
        row[left_prefix + "_over_" + right_prefix + "_query_ops"] = fixed(lops / rops, 6);
        row[left_prefix + "_query_ops_change_pct"] = fixed((lops / rops - 1.0) * 100.0, 3);
        row[left_prefix + "_throughput_gib_s_p50"] = fixed(lgib, 8);
        row[right_prefix + "_throughput_gib_s_p50"] = fixed(rgib, 8);
        row[left_prefix + "_over_" + right_prefix + "_gib_s"] = fixed(lgib / rgib, 6);
        row[left_prefix + "_gib_s_change_pct"] = fixed((lgib / rgib - 1.0) * 100.0, 3);
        row[left_prefix + "_compile_ns_p50"] = fixed(lcompile, 0);
        row[right_prefix + "_compile_ns_p50"] = fixed(rcompile, 0);
        row[left_prefix + "_over_" + right_prefix + "_compile_ns"] = fixed(lcompile / rcompile, 6);
        if (left_name == "accombo") {
            row["accombo_ids_per_query"] = left.at("ids_per_query");
            row["ac_on_combo_ids_per_query"] = right.at("ids_per_query");
            row["accombo_candidates_per_query"] = left.at("configured_candidates_per_query");
            row["ac_on_combo_candidates_per_query"] = right.at("configured_candidates_per_query");
        }
        output.push_back(row);
    }
    (void)fields;
    return output;
}

static int write_engine_comparison(const std::vector<Row> &rows,
                                   const std::string &output, bool require_pairs)
{
    const std::vector<std::string> keys = {"machine", "algorithm", "mode", "rule_count",
        "atomic_rule_count", "combination_rule_count", "query_count", "payload_size",
        "configured_hit_rate", "workers", "cpu_list"};
    std::vector<std::string> fields = keys;
    fields.insert(fields.end(), {"engine", "engine_version", "engine_config", "dpdk_mem_mb",
        "baseline_engine_version", "baseline_engine_config", "engine_query_ops_p50",
        "megascan_query_ops_p50", "engine_over_megascan_query_ops",
        "engine_throughput_gib_s_p50", "megascan_throughput_gib_s_p50",
        "engine_over_megascan_gib_s", "engine_compile_ns_p50", "megascan_compile_ns_p50",
        "engine_over_megascan_compile_ns", "engine_correctness", "megascan_correctness",
        "status"});
    std::map<std::string, std::vector<Row>> baselines;
    for (const Row &row : rows) {
        if (row.at("engine") == "megascan") baselines[key_of(row, keys)].push_back(row);
    }
    std::vector<Row> comparisons;
    bool failed = false;
    for (const Row &candidate : rows) {
        if (candidate.at("engine") == "megascan") continue;
        auto found = baselines.find(key_of(candidate, keys));
        if (found == baselines.end() || found->second.size() != 1) {
            if (require_pairs) {
                std::cerr << "外部引擎缺少唯一的同口径 Megascan 基线："
                          << candidate.at("engine") << ' ' << candidate.at("algorithm")
                          << ' ' << candidate.at("mode") << '\n';
                failed = true;
            }
            continue;
        }
        const Row &baseline = found->second.front();
        Row row;
        for (const std::string &key : keys) row[key] = candidate.at(key);
        for (const char *key : {"engine", "engine_version", "engine_config", "dpdk_mem_mb"})
            row[key] = candidate.at(key);
        row["baseline_engine_version"] = baseline.at("engine_version");
        row["baseline_engine_config"] = baseline.at("engine_config");
        for (const std::string metric : {"query_ops", "throughput_gib_s", "compile_ns"}) {
            const std::string name = metric + "_p50";
            row["engine_" + name] = candidate.at(name);
            row["megascan_" + name] = baseline.at(name);
            const std::string suffix = metric == "throughput_gib_s" ? "gib_s" : metric;
            row["engine_over_megascan_" + suffix] =
                number(baseline, name) == 0.0 ? "" :
                fixed(number(candidate, name) / number(baseline, name), 6);
        }
        row["engine_correctness"] = candidate.at("correctness");
        row["megascan_correctness"] = baseline.at("correctness");
        const bool correct = candidate.at("correctness") == "PASS" &&
                             baseline.at("correctness") == "PASS" &&
                             std::fabs(number(candidate, "ids_per_query") -
                                       number(baseline, "ids_per_query")) <= 1e-8 &&
                             std::fabs(number(candidate, "observed_hit_rate") -
                                       number(baseline, "observed_hit_rate")) <= 1e-8;
        row["status"] = correct ? "PASS" : "FAIL";
        failed |= !correct;
        comparisons.push_back(row);
    }
    if (write_csv(output, fields, comparisons) != 0) return 1;
    if (require_pairs && comparisons.empty()) {
        std::cerr << "没有可比较的外部引擎与 Megascan 数据。\n";
        return 1;
    }
    return failed ? 2 : 0;
}

static int summarize_dynamic_delete(const std::string &out_dir, bool &failed)
{
    std::vector<Row> raw = read_csv(out_dir + "/raw_delete_trials.csv");
    const std::vector<std::string> group_fields = {
        "machine", "algorithm", "rule_count", "atomic_rule_count",
        "combination_rule_count", "target_kind", "locator",
        "removed_alias", "removed_key_len", "removed_key", "affected_id",
        "workers", "cpu_list", "engine", "engine_version", "engine_config"};
    const std::vector<std::string> check_fields = {
        "failed_batch_rejected", "failed_batch_unchanged", "delete_success",
        "repeat_delete_rejected", "scratch_refresh", "stream_stale",
        "stream_reset", "post_delete_block", "post_delete_stream",
        "semantic_effect"};
    const std::vector<std::string> fields = {
        "machine", "algorithm", "rule_count", "atomic_rule_count",
        "combination_rule_count", "target_kind", "locator",
        "removed_alias", "removed_key_len", "removed_key", "affected_id",
        "workers", "cpu_list", "engine", "engine_version", "engine_config", "trials",
        "delete_ns_min", "delete_ns_p50", "delete_ns_p95", "delete_ns_max",
        "rules_per_second_p50",
        "failed_batch_rejected", "failed_batch_unchanged", "delete_success",
        "repeat_delete_rejected", "scratch_refresh", "stream_stale",
        "stream_reset", "post_delete_block", "post_delete_stream",
        "semantic_effect", "correctness"};
    std::map<std::string, std::vector<Row>> groups;
    std::vector<Row> summary;

    for (const Row &row : raw) {
        groups[key_of(row, group_fields)].push_back(row);
    }
    for (const auto &item : groups) {
        const Row &first = item.second.front();
        Row row;
        std::vector<double> latency;
        std::vector<double> rate;
        bool correct = true;

        for (const std::string &field : group_fields) {
            row[field] = first.at(field);
        }
        for (const std::string &field : check_fields) {
            row[field] = "NOT_RUN";
        }
        for (const Row &trial : item.second) {
            latency.push_back(number(trial, "delete_ns"));
            rate.push_back(number(trial, "rules_per_second"));
            correct &= trial.at("correctness") == "PASS";
            for (const std::string &field : check_fields) {
                auto value = trial.find(field);
                if (value == trial.end()) {
                    if (row[field] != "FAIL") row[field] = "NOT_RECORDED";
                } else if (value->second == "FAIL") {
                    row[field] = "FAIL";
                    correct = false;
                } else if (value->second == "PASS" &&
                           row[field] != "FAIL" &&
                           row[field] != "NOT_RECORDED") {
                    row[field] = "PASS";
                }
            }
        }
        row["trials"] = std::to_string(item.second.size());
        row["delete_ns_min"] =
            fixed(*std::min_element(latency.begin(), latency.end()), 0);
        row["delete_ns_p50"] = fixed(median(latency), 0);
        row["delete_ns_p95"] = fixed(percentile(latency, 0.95), 0);
        row["delete_ns_max"] =
            fixed(*std::max_element(latency.begin(), latency.end()), 0);
        row["rules_per_second_p50"] = fixed(median(rate), 8);
        row["correctness"] = correct ? "PASS" : "FAIL";
        failed |= !correct;
        summary.push_back(row);
    }
    return write_csv(out_dir + "/dynamic_delete_summary.csv", fields, summary);
}
} // namespace

int demo_920hg_summarize(const std::string &out_dir, double max_difference)
{
    std::vector<Row> raw = read_csv(out_dir + "/raw_trials.csv");
    if (raw.empty()) {
        std::cerr << "原始 CSV 没有数据。\n";
        return 1;
    }
    const std::vector<std::string> group_fields = {"machine", "algorithm", "mode",
        "rule_count", "atomic_rule_count", "combination_rule_count", "query_count",
        "payload_size", "configured_hit_rate", "engine", "engine_version",
        "engine_config", "dpdk_mem_mb", "workers", "cpu_list"};
    const std::vector<std::string> summary_fields = {"machine", "algorithm", "mode",
        "rule_count", "atomic_rule_count", "combination_rule_count", "query_count",
        "payload_size", "configured_hit_rate", "engine", "engine_version", "engine_config",
        "dpdk_mem_mb", "workers", "cpu_list", "trials",
        "query_ops_p50", "throughput_gib_s_p50", "elapsed_ns_p50", "compile_ns_p50",
        "rss_compile_growth_kb_p50", "observed_hit_rate", "ids_per_query",
        "configured_candidates_per_query", "runtime_init_ns_p50", "correctness"};
    std::map<std::string, std::vector<Row>> groups;
    for (const Row &row : raw) groups[key_of(row, group_fields)].push_back(row);
    std::vector<Row> summary;
    bool failed = false;
    for (const auto &item : groups) {
        const Row &first = item.second.front();
        Row row;
        for (const std::string &field : group_fields) row[field] = first.at(field);
        row["workers"] = first.at("workers");
        row["cpu_list"] = first.at("cpu_list");
        row["trials"] = std::to_string(item.second.size());
        bool correct = true;
        std::vector<double> ops, gib, elapsed, compile, rss, runtime;
        for (const Row &trial : item.second) {
            ops.push_back(number(trial, "query_ops"));
            gib.push_back(number(trial, "throughput_gib_s"));
            elapsed.push_back(number(trial, "elapsed_ns"));
            compile.push_back(number(trial, "compile_ns"));
            rss.push_back(number(trial, "rss_compile_growth_kb"));
            runtime.push_back(number(trial, "runtime_init_ns"));
            correct &= trial.at("actual_matches") == trial.at("expected_hits") &&
                       trial.at("reported_ids") == trial.at("expected_ids");
        }
        double queries = number(first, "query_count");
        row["query_ops_p50"] = fixed(median(ops), 2);
        row["throughput_gib_s_p50"] = fixed(median(gib), 8);
        row["elapsed_ns_p50"] = fixed(median(elapsed), 0);
        row["compile_ns_p50"] = fixed(median(compile), 0);
        row["rss_compile_growth_kb_p50"] = fixed(median(rss), 0);
        row["runtime_init_ns_p50"] = fixed(median(runtime), 0);
        row["observed_hit_rate"] = fixed(number(first, "actual_matches") / queries, 8);
        row["ids_per_query"] = fixed(number(first, "reported_ids") / queries, 8);
        row["configured_candidates_per_query"] = fixed(number(first, "expected_candidates") / queries, 8);
        row["correctness"] = correct ? "PASS" : "FAIL";
        failed |= !correct;
        summary.push_back(row);
    }
    write_csv(out_dir + "/summary.csv", summary_fields, summary);
    if (summarize_dynamic_delete(out_dir, failed) != 0) {
        return 1;
    }

    const std::vector<std::string> mode_key = {"machine", "algorithm", "rule_count",
        "atomic_rule_count", "combination_rule_count", "query_count", "payload_size",
        "configured_hit_rate", "engine", "engine_version", "engine_config",
        "dpdk_mem_mb", "workers", "cpu_list"};
    std::map<std::string, std::map<std::string, Row>> modes;
    for (const Row &row : summary) if (row.at("mode") == "block" || row.at("mode") == "stream-full")
        modes[key_of(row, mode_key)][row.at("mode")] = row;
    std::vector<Row> mode_rows, gate_rows;
    for (const auto &item : modes) {
        if (!item.second.count("block") || !item.second.count("stream-full")) {
            if (item.second.begin()->second.at("engine") == "megascan") failed = true;
            continue;
        }
        const Row &block = item.second.at("block"), &stream = item.second.at("stream-full");
        Row row;
        for (const std::string &field : mode_key) row[field] = block.at(field);
        double bops = number(block, "query_ops_p50"), sops = number(stream, "query_ops_p50");
        double bgib = number(block, "throughput_gib_s_p50"), sgib = number(stream, "throughput_gib_s_p50");
        double ratio = sops / bops, difference = std::fabs(ratio - 1.0);
        row["block_query_ops_p50"] = fixed(bops, 2);
        row["stream_query_ops_p50"] = fixed(sops, 2);
        row["stream_over_block_query_ops"] = fixed(ratio, 6);
        row["block_throughput_gib_s_p50"] = fixed(bgib, 8);
        row["stream_throughput_gib_s_p50"] = fixed(sgib, 8);
        row["stream_over_block_gib_s"] = fixed(sgib / bgib, 6);
        row["absolute_difference"] = fixed(difference, 6);
        row["limit"] = fixed(max_difference, 6);
        // The 10% block/stream performance contract belongs to Megascan.
        // External engines can use different block and stream algorithms (for
        // example Daachorse's block prefilter versus its streaming stepper).
        // Keep their ratios, while correctness remains checked per mode above.
        const bool gate_applies = block.at("engine") == "megascan";
        row["status"] = !gate_applies ? "NOT_APPLICABLE" :
                        difference <= max_difference ? "PASS" : "FAIL";
        failed |= gate_applies && row["status"] == "FAIL";
        mode_rows.push_back(row);
        Row gate = row;
        gate.erase("atomic_rule_count"); gate.erase("combination_rule_count");
        gate["stream_over_block"] = gate["stream_over_block_query_ops"];
        gate_rows.push_back(gate);
    }
    const std::vector<std::string> mode_fields = {"machine", "algorithm", "rule_count",
        "atomic_rule_count", "combination_rule_count", "query_count", "payload_size",
        "configured_hit_rate", "engine", "engine_version", "engine_config",
        "dpdk_mem_mb", "workers", "cpu_list", "block_query_ops_p50", "stream_query_ops_p50",
        "stream_over_block_query_ops", "block_throughput_gib_s_p50",
        "stream_throughput_gib_s_p50", "stream_over_block_gib_s",
        "absolute_difference", "limit", "status"};
    write_csv(out_dir + "/block_vs_stream.csv", mode_fields, mode_rows);
    const std::vector<std::string> gate_fields = {"machine", "algorithm", "rule_count",
        "query_count", "payload_size", "configured_hit_rate", "engine", "engine_version",
        "engine_config", "dpdk_mem_mb", "workers", "cpu_list", "block_query_ops_p50",
        "stream_query_ops_p50", "stream_over_block", "absolute_difference", "limit", "status"};
    write_csv(out_dir + "/block_stream_gate.csv", gate_fields, gate_rows);

    const std::vector<std::string> pair_base = {"machine", "mode", "rule_count",
        "query_count", "payload_size", "configured_hit_rate", "engine", "engine_version",
        "engine_config", "dpdk_mem_mb", "workers", "cpu_list"};
    auto pair_fields = [&](const std::string &left, const std::string &right) {
        std::vector<std::string> fields = pair_base;
        for (const std::string suffix : {"query_ops_p50", "throughput_gib_s_p50", "compile_ns_p50"}) {
            fields.push_back(left + "_" + suffix);
            fields.push_back(right + "_" + suffix);
            std::string metric = suffix == "query_ops_p50" ? "query_ops" :
                                 suffix == "throughput_gib_s_p50" ? "gib_s" : "compile_ns";
            fields.push_back(left + "_over_" + right + "_" + metric);
            if (metric != "compile_ns") fields.push_back(left + "_" + metric + "_change_pct");
        }
        return fields;
    };
    std::vector<Row> ac_compare = pair_algorithms(summary, "accombo", "ac", {}, "accombo", "ac");
    const std::vector<std::string> ac_compare_fields = {"machine", "mode", "rule_count",
        "query_count", "payload_size", "configured_hit_rate", "engine", "engine_version",
        "engine_config", "dpdk_mem_mb", "workers", "cpu_list", "ac_query_ops_p50",
        "accombo_query_ops_p50", "accombo_over_ac_query_ops",
        "ac_throughput_gib_s_p50", "accombo_throughput_gib_s_p50",
        "accombo_over_ac_gib_s", "ac_compile_ns_p50", "accombo_compile_ns_p50",
        "accombo_over_ac_compile_ns"};
    write_csv(out_dir + "/accombo_vs_ac.csv", ac_compare_fields, ac_compare);
    std::vector<Row> combo = pair_algorithms(summary, "accombo", "ac_on_combo", {}, "accombo", "ac_on_combo");
    std::vector<std::string> combo_fields = pair_fields("accombo", "ac_on_combo");
    combo_fields.insert(combo_fields.end(), {"accombo_ids_per_query", "ac_on_combo_ids_per_query",
        "accombo_candidates_per_query", "ac_on_combo_candidates_per_query"});
    write_csv(out_dir + "/accombo_vs_ac_on_combo.csv", combo_fields, combo);
    write_csv(out_dir + "/accombo_vs_ac_same_data.csv", combo_fields, combo);
    const int engine_comparison = write_engine_comparison(
        summary, out_dir + "/engine_vs_megascan.csv", false);
    if (engine_comparison == 1) return 1;
    failed |= engine_comparison == 2;

    std::cout << "结果整理完成：行数=" << raw.size() << " 分组=" << summary.size() << '\n';
    return failed ? 2 : 0;
}

int demo_920hg_compare_engines(const std::string &baseline_path,
                               const std::string &engine_path,
                               const std::string &output)
{
    std::vector<Row> baselines = read_csv(baseline_path);
    std::vector<Row> candidates = read_csv(engine_path);
    if (baselines.empty() || candidates.empty()) {
        std::cerr << "基线或外部引擎 summary.csv 没有数据。\n";
        return 1;
    }
    baselines.insert(baselines.end(), candidates.begin(), candidates.end());
    return write_engine_comparison(baselines, output, true);
}

int demo_920hg_compare(const std::string &left_path, const std::string &right_path,
                       const std::string &left_env_path, const std::string &right_env_path,
                       const std::string &output, double min_speedup)
{
    const std::vector<std::string> keys = {"algorithm", "mode", "rule_count",
        "atomic_rule_count", "combination_rule_count", "query_count", "payload_size",
        "configured_hit_rate", "engine", "engine_version", "engine_config",
        "dpdk_mem_mb", "workers", "cpu_list"};
    std::vector<Row> left_rows = read_csv(left_path), right_rows = read_csv(right_path);
    std::map<std::string, Row> left, right;
    for (const Row &row : left_rows) left[key_of(row, keys)] = row;
    for (const Row &row : right_rows) right[key_of(row, keys)] = row;
    const std::vector<std::string> fields = {"algorithm", "mode", "rule_count",
        "atomic_rule_count", "combination_rule_count", "query_count", "payload_size",
        "configured_hit_rate", "engine", "engine_version", "engine_config",
        "dpdk_mem_mb", "workers", "cpu_list", "correctness_920", "correctness_hg", "query_ops_920",
        "query_ops_hg", "query_ops_920_over_hg", "gib_s_920", "gib_s_hg",
        "gib_s_920_over_hg", "compile_ms_920", "compile_ms_hg",
        "compile_speed_920_over_hg", "min_920_over_hg", "status"};
    std::vector<Row> output_rows;
    bool failed = left.empty() || right.empty() || left.size() != right.size();
    std::map<std::string, std::string> left_env = read_env(left_env_path);
    std::map<std::string, std::string> right_env = read_env(right_env_path);
    const std::vector<std::string> fingerprints = {"MEGASCAN_COMMIT", "SOURCE_DIRTY",
        "ms_scratch_source_sha256", "ms_stream_source_sha256", "ms_acdb_source_sha256",
        "ms_database_source_sha256",
        "bench_source_sha256", "driver_source_sha256", "summarize_source_sha256",
        "manifest_sha256"};
    for (const std::string &field : fingerprints) {
        if (!left_env.count(field) || !right_env.count(field) ||
            left_env[field] != right_env[field]) {
            std::cerr << "环境指纹不一致或缺失：" << field << '\n';
            failed = true;
        }
    }
    // Legacy environments lack these fields. Once either side records them,
    // require matching adapter versions and runtime configuration.
    const std::vector<std::string> engine_fingerprints = {"ENGINE", "DAAC_PREFILTER",
        "DPDK_MEM_MB", "DPDK_HASH_FUNCTION", "DPDK_EXPECTED_VERSION", "BASELINE_DPDK_ENABLED", "BASELINE_DPDK_VERSION",
        "BASELINE_DPDK_EXPECTED_VERSION",
        "BASELINE_DAACHORSE_ENABLED", "BASELINE_DAACHORSE_VERSION", "BASELINE_BUILD_TYPE",
        "baseline_adapter_source_sha256", "daachorse_adapter_source_sha256"};
    for (const std::string &field : engine_fingerprints) {
        if ((left_env.count(field) || right_env.count(field)) &&
            (!left_env.count(field) || !right_env.count(field) || left_env[field] != right_env[field])) {
            std::cerr << "引擎构建或配置不一致：" << field << '\n';
            failed = true;
        }
    }
    if (left_env["SOURCE_DIRTY"] != "0" || right_env["SOURCE_DIRTY"] != "0") failed = true;
    for (const auto &item : left) {
        if (!right.count(item.first)) { failed = true; continue; }
        const Row &l = item.second, &r = right.at(item.first);
        Row row;
        for (const std::string &field : keys) row[field] = l.at(field);
        double lops = number(l, "query_ops_p50"), rops = number(r, "query_ops_p50");
        double lgib = number(l, "throughput_gib_s_p50"), rgib = number(r, "throughput_gib_s_p50");
        double lcompile = number(l, "compile_ns_p50") / 1e6;
        double rcompile = number(r, "compile_ns_p50") / 1e6;
        row["correctness_920"] = l.at("correctness"); row["correctness_hg"] = r.at("correctness");
        row["query_ops_920"] = fixed(lops, 2); row["query_ops_hg"] = fixed(rops, 2);
        row["query_ops_920_over_hg"] = fixed(lops / rops, 6);
        row["gib_s_920"] = fixed(lgib, 8); row["gib_s_hg"] = fixed(rgib, 8);
        row["gib_s_920_over_hg"] = fixed(lgib / rgib, 6);
        row["compile_ms_920"] = fixed(lcompile, 3); row["compile_ms_hg"] = fixed(rcompile, 3);
        row["compile_speed_920_over_hg"] = fixed(rcompile / lcompile, 6);
        row["min_920_over_hg"] = fixed(min_speedup, 6);
        bool pass = l.at("correctness") == "PASS" && r.at("correctness") == "PASS" && lops / rops >= min_speedup;
        row["status"] = pass ? "PASS" : "FAIL";
        failed |= !pass;
        output_rows.push_back(row);
    }
    write_csv(output, fields, output_rows);
    std::cout << "对比完成：" << output << '\n';
    return failed ? 2 : 0;
}
