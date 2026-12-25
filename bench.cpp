#include "index_file.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int seed = 1207, warmups = 3;
constexpr std::size_t k = 10;
constexpr std::array<const char*, 3> paths{"scan", "index", "pruned"};

struct Query { std::string text; std::size_t k; };
struct Regime {
    const char* label;
    std::vector<Query> queries;
    std::array<std::vector<double>, paths.size()> samples{};
};

double micros(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::micro>(to - from).count();
}
double quantile(std::vector<double> data, double q) {
    std::sort(data.begin(), data.end());
    return data[static_cast<std::size_t>(std::ceil(q * data.size())) - 1];
}

// Queries whose median pruned time is above the better median of the other two paths.
// Samples are stored pass by pass, so one query's timings are `queries` apart.
std::size_t pruned_losses(const Regime& regime) {
    const auto queries = regime.queries.size();
    std::size_t losses = 0;
    for (std::size_t q = 0; q < queries; ++q) {
        std::array<double, paths.size()> median;
        for (std::size_t path = 0; path < paths.size(); ++path) {
            std::vector<double> times;
            for (auto i = q; i < regime.samples[path].size(); i += queries) times.push_back(regime.samples[path][i]);
            median[path] = quantile(std::move(times), 0.50);
        }
        losses += median[2] > std::min(median[0], median[1]);
    }
    return losses;
}

// Every regime must hold the same number of queries; they are interleaved.
void run(const std::vector<std::string>& lines, std::vector<Regime> regimes) {
    const auto start = Clock::now();
    const search::Corpus corpus(lines);
    const auto prepared = Clock::now();
    const search::Index index(corpus);
    const auto indexed = Clock::now();
    const search::PrunedIndex pruned(corpus);
    const auto blocked = Clock::now();
    const auto per_regime = regimes.front().queries.size();
    // Fewer passes on a large corpus keep the run near a minute.
    const int passes = lines.size() > 100000 ? 3 : 12;
    std::size_t comparisons = 0;
    for (int round = 0; round < warmups + passes; ++round) {
        for (std::size_t i = 0; i < per_regime * regimes.size(); ++i) {
            auto& regime = regimes[i % regimes.size()];
            const auto& query = regime.queries[i / regimes.size()];
            std::array<search::Hits, paths.size()> hits;
            for (std::size_t j = 0; j < paths.size(); ++j) {
                const auto path = (round + i + j) % paths.size();
                const auto begin = Clock::now();
                if (path == 0) hits[path] = corpus.scan(query.text, query.k);
                if (path == 1) hits[path] = index.retrieve(query.text, query.k);
                if (path == 2) hits[path] = pruned.retrieve(query.text, query.k);
                const auto end = Clock::now();
                if (round >= warmups) regime.samples[path].push_back(micros(begin, end));
            }
            if (hits[0] != hits[1] || hits[0] != hits[2]) throw std::logic_error("top-k mismatch for " + query.text);
            ++comparisons;
        }
    }
    const auto encoding = Clock::now();
    const auto file = search::encode(pruned, lines);
    const auto encoded = Clock::now();
    search::decode(file);
    const auto decoded = Clock::now();
    std::size_t text_bytes = 0;
    for (const auto& line : lines) text_bytes += line.size();
    for (const auto& term : pruned.dictionary().ids) text_bytes += term.first.size();

    std::cout << std::fixed << std::setprecision(3)
              << "documents=" << lines.size() << " queries=" << per_regime * regimes.size()
              << " warmup_passes=" << warmups << " measured_passes=" << passes << '\n'
              << "common_preparation_ms=" << micros(start, prepared) / 1000
              << " index_build_ms=" << micros(prepared, indexed) / 1000
              << " pruned_build_ms=" << micros(indexed, blocked) / 1000
              << " postings=" << index.posting_count() << " reserved_index_bytes=" << index.reserved_bytes()
              << " reserved_pruned_bytes=" << pruned.reserved_bytes() << '\n'
              << "file_bytes=" << file.size() << " file_bytes_without_text=" << file.size() - text_bytes
              << " encode_ms=" << micros(encoding, encoded) / 1000
              << " decode_ms=" << micros(encoded, decoded) / 1000 << '\n'
              << "regime,k,samples_per_path";
    for (auto path : paths) std::cout << ',' << path << "_p50_us," << path << "_p95_us";
    std::cout << ",queries,pruned_slower,postings_matched,postings_scored\n";
    for (const auto& regime : regimes) {
        std::cout << regime.label << ',' << regime.queries.front().k << ',' << regime.samples[0].size();
        for (const auto& path : regime.samples) std::cout << ',' << quantile(path, 0.50) << ',' << quantile(path, 0.95);
        std::size_t matched = 0, scored = 0, one = 0;
        for (const auto& query : regime.queries) {
            // With room for every document nothing can be skipped, so this counts the full lists.
            pruned.retrieve(query.text, lines.size(), &one);
            matched += one;
            pruned.retrieve(query.text, query.k, &one);
            scored += one;
        }
        std::cout << ',' << per_regime << ',' << pruned_losses(regime) << ',' << matched << ',' << scored << '\n';
    }
    std::cout << "exact_top_k_comparisons=" << comparisons << '\n';
}
}

void benchmark(std::size_t docs) {
    if (docs == 0) throw std::invalid_argument("DOCS must be positive");
    std::mt19937 rng(seed);
    std::vector<std::string> lines;
    for (std::size_t i = 0; i < docs; ++i) {
        std::string doc = "stock item" + std::to_string(i);
        for (int j = 0; j < 10; ++j) doc += " part" + std::to_string(rng() % 256);
        lines.push_back(std::move(doc));
    }
    // The last regime repeats the common term but keeps every match, so nothing can be skipped.
    std::vector<Regime> regimes{{"rare", {}}, {"common", {}}, {"mixed", {}}, {"unknown", {}}, {"common_all", {}}};
    for (int i = 0; i < 12; ++i) {
        regimes[0].queries.push_back({"item" + std::to_string(rng() % docs), k});
        regimes[1].queries.push_back({"stock", k});
        regimes[2].queries.push_back({"part" + std::to_string(rng() % 256) + " item" + std::to_string(i), k});
        regimes[3].queries.push_back({"absent" + std::to_string(i), k});
        regimes[4].queries.push_back({"stock", docs});
    }
    std::cout << "seed=" << seed << ' ';
    run(lines, std::move(regimes));
}

void benchmark(const std::vector<std::string>& lines, const std::vector<std::string>& queries) {
    if (queries.empty()) throw std::invalid_argument("no queries");
    std::vector<Regime> regimes{{"file_k10", {}}, {"file_k100", {}}, {"file_all", {}}};
    for (const auto& query : queries) {
        regimes[0].queries.push_back({query, k});
        regimes[1].queries.push_back({query, 100});
        regimes[2].queries.push_back({query, lines.size()});
    }
    run(lines, std::move(regimes));
}
