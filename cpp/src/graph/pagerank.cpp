#include "startorch/graph/pagerank.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {
    using Clock = std::chrono::steady_clock;

    double seconds_since(const Clock::time_point start) {
        return std::chrono::duration<double>(Clock::now() - start).count();
    }

    // Runs fn(k) for every chunk k in [0, chunks): each thread takes the next
    // chunk until none are left. fn must not throw; each chunk writes only its
    // own outputs.
    template <typename F>
    void for_each_chunk(const int threads, const std::uint64_t chunks, F&& fn) {
        std::atomic<std::uint64_t> next{0};
        auto worker = [&]() {
            for (std::uint64_t k; (k = next.fetch_add(1, std::memory_order_relaxed)) < chunks;) fn(k);
        };
        const std::uint64_t helpers = std::min<std::uint64_t>(static_cast<std::uint64_t>(threads), chunks);
        std::vector<std::thread> pool;
        for (std::uint64_t t = 1; t < helpers; ++t) pool.emplace_back(worker);
        worker();
        for (std::thread& thread : pool) thread.join();
    }

    // Chunk k of pass 1 is papers [k·n/chunks, (k+1)·n/chunks).
    std::uint64_t paper_bound(const std::uint64_t k, const std::uint64_t n, const std::uint64_t chunks) {
        return k * n / chunks;  // n ≤ 2³² and chunks ≤ n, so no overflow
    }

    // Pass 2's chunks: ranges of cited papers with about equal edges + papers,
    // so a few heavily cited papers cannot leave one thread far behind.
    // Chunk k is [bounds[k], bounds[k + 1]).
    std::vector<std::uint64_t> balanced_bounds(const std::span<const edge_t> offsets, const std::uint64_t n,
                                               const std::uint64_t chunks) {
        const std::uint64_t total = offsets[n] + n;
        std::vector<std::uint64_t> bounds(chunks + 1, n);
        bounds[0] = 0;
        for (std::uint64_t k = 1; k < chunks; ++k) {
            const auto target = static_cast<unsigned __int128>(total) * k / chunks;
            std::uint64_t lo = bounds[k - 1], hi = n;
            while (lo < hi) {  // the first paper p with offsets[p] + p >= target
                const std::uint64_t mid = lo + (hi - lo) / 2;
                if (offsets[mid] + mid < target) lo = mid + 1; else hi = mid;
            }
            bounds[k] = lo;
        }
        return bounds;
    }

    // The offsets and source ids PageRank indexes with, so a corrupt graph
    // fails here instead of reading out of bounds. verify_graph checks more.
    void check_graph(const GraphReader& graph, const int threads, const std::uint64_t chunks) {
        const auto offsets = graph.offsets();
        const auto sources = graph.sources();
        const std::uint64_t n = graph.metadata().n, m = graph.metadata().m;
        if (offsets[0] != 0 || offsets[n] != m) {
            throw std::runtime_error(std::format(
                "The graph in {} has offsets from {} to {}, not 0 to m = {}. Run verify-graph, then rebuild it.",
                graph.dir().string(), offsets[0], offsets[n], m
            ));
        }
        for (std::uint64_t p = 0; p < n; ++p) {
            if (offsets[p + 1] < offsets[p]) {
                throw std::runtime_error(std::format(
                    "The graph in {} has decreasing offsets at paper {}. Run verify-graph, then rebuild it.",
                    graph.dir().string(), p
                ));
            }
        }
        std::vector<std::uint64_t> bad(chunks, 0);
        for_each_chunk(threads, chunks, [&](const std::uint64_t k) {
            const std::uint64_t lo = k * m / chunks, hi = (k + 1) * m / chunks;
            std::uint64_t count = 0;
            for (std::uint64_t e = lo; e < hi; ++e) count += sources[e] >= n;
            bad[k] = count;
        });
        std::uint64_t total = 0;
        for (const std::uint64_t count : bad) total += count;
        if (total > 0) {
            throw std::runtime_error(std::format(
                "The graph in {} has {} source ids at or above n = {}. Run verify-graph, then rebuild it.",
                graph.dir().string(), total, n
            ));
        }
    }

    std::uint64_t peak_rss_bytes() {
        std::ifstream status("/proc/self/status");
        for (std::string line; std::getline(status, line);) {
            if (line.rfind("VmHWM:", 0) == 0) return std::stoull(line.substr(6)) * 1024;
        }
        return 0;
    }

    // iterations.csv: the header, then one flushed row per iteration.
    class IterationLog {
    public:
        explicit IterationLog(const std::optional<fs::path>& path) {
            if (!path) return;
            if (!path->parent_path().empty()) fs::create_directories(path->parent_path());
            file.emplace(*path, "w");
            write(std::format("{}\n", ITERATIONS_CSV_HEADER));
        }
        void add(const IterationStats& it) {
            if (!file) return;
            // Shortest round-trip form; the first iteration has no ratio.
            const std::string ratio = std::isnan(it.ratio) ? "" : std::format("{}", it.ratio);
            write(std::format("{},{},{},{},{},{},{},{},{},{}\n", it.iteration, it.l1_change, ratio, it.alpha,
                              it.dangling_mass, it.mass_error, it.max_score, it.pass1_seconds, it.pass2_seconds,
                              it.edges_per_second));
        }
    private:
        std::optional<SafeFile> file;
        void write(const std::string& text) {
            if (std::fputs(text.c_str(), file->get()) < 0 || std::fflush(file->get()) != 0) {
                throw std::runtime_error("Failed to write the PageRank iteration log.");
            }
        }
    };
}

void PageRankParams::validate() const {
    if (!(follow_prob > 0.0 && follow_prob < 1.0)) {
        throw std::invalid_argument(std::format("follow_prob must be strictly between 0 and 1, got {}.", follow_prob));
    }
    if (!(tolerance > 0.0) || !std::isfinite(tolerance)) {
        throw std::invalid_argument(std::format("tolerance must be positive, got {}.", tolerance));
    }
    if (max_iterations < 1) throw std::invalid_argument(std::format("max_iterations must be at least 1, got {}.", max_iterations));
    if (threads < 1) throw std::invalid_argument(std::format("threads must be at least 1, got {}.", threads));
    if (chunks < 1) throw std::invalid_argument("chunks must be at least 1.");
}

std::optional<std::string> mass_problem(const double mass_error) {
    if (std::isfinite(mass_error) && std::abs(mass_error) <= MASS_TOLERANCE) return std::nullopt;
    return std::format("the total score is off from 1 by {}, more than {}", mass_error, MASS_TOLERANCE);
}

std::optional<std::string> contraction_problem(const double previous_change, const double change, const double follow_prob) {
    if (!std::isfinite(change)) return std::format("the change is {}", change);
    if (!(previous_change > CONTRACTION_FLOOR)) return std::nullopt;
    // Each step shrinks the change by at least follow_prob, exactly. The slack
    // covers rounding: relative for the factor, absolute for the sum of n
    // rounded terms, each off by about one ulp of a score that adds up to 1.
    if (change <= follow_prob * previous_change * (1 + 1e-9) + 1e-14) return std::nullopt;
    return std::format("the change went from {} to {}, a ratio of {:.6g}, above follow_prob = {}",
                       previous_change, change, change / previous_change, follow_prob);
}

PageRankResult compute_pagerank(const GraphReader& graph, const PageRankParams& params,
                                const std::optional<fs::path>& csv_path) {
    params.validate();
    Logger logger(__FILE_NAME__, Logger::INFO);
    const auto start = Clock::now();
    const auto& meta = graph.metadata();
    const std::uint64_t n = meta.n, m = meta.m;
    const double d = params.follow_prob;
    // Never more chunks than papers, so no pass-1 chunk is empty by construction.
    const std::uint64_t chunks = std::min(params.chunks, n);
    const auto offsets = graph.offsets();
    const auto sources = graph.sources();
    const auto out_degree = graph.out_degree();

    logger.log(std::format(
        "PageRank on {}: n = {}, m = {}, {} dangling, {} uncited; follow_prob = {}, tolerance = {}, "
        "max_iterations = {}, {} threads, {} chunks.",
        graph.dir().string(), n, m, meta.dangling, meta.uncited, d, params.tolerance, params.max_iterations,
        params.threads, chunks
    ));
    check_graph(graph, params.threads, chunks);
    const std::vector<std::uint64_t> bounds = balanced_bounds(offsets, n, chunks);
    IterationLog csv(csv_path);

    PageRankResult result;
    std::vector<double>& s = result.s;
    s.assign(n, 0.0);
    std::vector<double> c(n, 0.0);
    double alpha = 1.0 / static_cast<double>(n);

    std::vector<double> dangling_part(chunks), change_part(chunks), total_part(chunks), max_part(chunks);
    std::vector<std::uint64_t> bad_part(chunks);
    double previous_change = std::numeric_limits<double>::quiet_NaN();

    for (int iteration = 1; iteration <= params.max_iterations; ++iteration) {
        // Pass 1: each paper's share per citation, and the dangling mass.
        const auto pass1_start = Clock::now();
        for_each_chunk(params.threads, chunks, [&](const std::uint64_t k) {
            double dangling = 0.0;
            for (std::uint64_t u = paper_bound(k, n, chunks); u < paper_bound(k + 1, n, chunks); ++u) {
                const double x = s[u] + alpha;
                if (out_degree[u] > 0) {
                    c[u] = x / out_degree[u];
                } else {
                    c[u] = 0.0;
                    dangling += x;
                }
            }
            dangling_part[k] = dangling;
        });
        double dangling_mass = 0.0;
        for (const double part : dangling_part) dangling_mass += part;
        const double new_alpha = (1.0 - d + d * dangling_mass) / static_cast<double>(n);
        const double pass1_seconds = seconds_since(pass1_start);

        // Pass 2: each cited paper's new score, read from c; s[p] is read just
        // before it is replaced.
        const auto pass2_start = Clock::now();
        for_each_chunk(params.threads, chunks, [&](const std::uint64_t k) {
            double change = 0.0, total = 0.0, largest = 0.0;
            std::uint64_t bad = 0;
            for (std::uint64_t p = bounds[k]; p < bounds[k + 1]; ++p) {
                double sum = 0.0;
                for (edge_t e = offsets[p]; e < offsets[p + 1]; ++e) sum += c[sources[e]];
                const double next = d * sum;
                change += std::abs((next + new_alpha) - (s[p] + alpha));
                total += next;
                largest = std::max(largest, next);
                bad += !(std::isfinite(next) && next >= 0.0);
                s[p] = next;
            }
            change_part[k] = change;
            total_part[k] = total;
            max_part[k] = largest;
            bad_part[k] = bad;
        });
        double change = 0.0, total = 0.0, largest = 0.0;
        std::uint64_t bad = 0;
        for (std::uint64_t k = 0; k < chunks; ++k) {
            change += change_part[k];
            total += total_part[k];
            largest = std::max(largest, max_part[k]);
            bad += bad_part[k];
        }
        const double pass2_seconds = seconds_since(pass2_start);

        IterationStats stats;
        stats.iteration = iteration;
        stats.l1_change = change;
        stats.ratio = iteration == 1 ? std::numeric_limits<double>::quiet_NaN() : change / previous_change;
        stats.alpha = new_alpha;
        stats.dangling_mass = dangling_mass;
        stats.mass_error = (total + static_cast<double>(n) * new_alpha) - 1.0;
        stats.max_score = static_cast<double>(n) * (largest + new_alpha);
        stats.pass1_seconds = pass1_seconds;
        stats.pass2_seconds = pass2_seconds;
        stats.edges_per_second = static_cast<double>(m) / std::max(pass1_seconds + pass2_seconds, 1e-9);
        result.history.push_back(stats);
        csv.add(stats);
        logger.log(std::format(
            "Iteration {}: change {:.3e}, ratio {:.4f}, alpha {:.6e}, dangling mass {:.6f}, mass error {:.2e}, "
            "max n*x {:.1f}, {:.2f} s + {:.2f} s.",
            iteration, change, stats.ratio, new_alpha, dangling_mass, stats.mass_error, stats.max_score,
            pass1_seconds, pass2_seconds
        ));

        auto fail = [&](const std::string& problem) {
            throw std::runtime_error(std::format("PageRank failed at iteration {}: {}.", iteration, problem));
        };
        if (bad > 0 || !std::isfinite(new_alpha) || new_alpha < 0.0) {
            fail(std::format("{} scores are not finite or are negative (alpha {})", bad, new_alpha));
        }
        if (const auto problem = mass_problem(stats.mass_error)) fail(*problem);
        if (iteration > 1) {
            if (const auto problem = contraction_problem(previous_change, change, d)) fail(*problem);
        }

        alpha = new_alpha;
        previous_change = change;
        if (change <= params.tolerance) {
            result.alpha = alpha;
            result.iterations = iteration;
            result.final_change = change;
            result.seconds = seconds_since(start);
            logger.log(std::format(
                "PageRank converged in {} iterations, {:.1f} s: final change {:.3e}, n*alpha {:.6f}, "
                "{} threads, peak memory {:.2f} GiB.",
                iteration, result.seconds, change, static_cast<double>(n) * alpha, params.threads,
                static_cast<double>(peak_rss_bytes()) / (1ull << 30)
            ));
            return result;
        }
    }
    throw std::runtime_error(std::format(
        "PageRank did not converge in {} iterations: the last change was {}, above the tolerance {}. "
        "At follow_prob {} this should not happen; see iterations.csv.",
        params.max_iterations, previous_change, params.tolerance, d
    ));
}
