#ifndef PAGERANK_H
#define PAGERANK_H

#include "startorch/graph/graph_reader.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

/**
 * @brief PageRank's settings (docs/pagerank.md §1.4). Defaults are the
 * design's; the config's [pagerank] table sets them per profile.
 */
struct PageRankParams {
    double follow_prob = 0.5;       // d: the chance of following a citation rather than teleporting
    double tolerance = 1e-10;       // stop once the L1 change of the full score is at most this
    int max_iterations = 50;        // fail if the tolerance is not reached by then
    int threads = 8;
    // The work is split into this many chunks whatever the thread count, and
    // partial sums are added in chunk order, so scores are bit-for-bit the same
    // for any number of threads. Changing it changes the last bits.
    std::uint64_t chunks = 4096;

    /** @throws std::invalid_argument if a value is out of range */
    void validate() const;
};

/**
 * @brief One iteration, as logged to the log and iterations.csv (§1.2).
 */
struct IterationStats {
    int iteration = 0;              // from 1
    double l1_change = 0.0;         // Δ: the L1 change of the full score s + α
    double ratio = 0.0;             // Δ over the previous Δ; NaN on the first iteration
    double alpha = 0.0;             // the new α
    double dangling_mass = 0.0;     // δ: the full score held by dangling papers, before this step
    double mass_error = 0.0;        // the new total score minus 1
    double max_score = 0.0;         // the largest n·x
    double pass1_seconds = 0.0;
    double pass2_seconds = 0.0;
    double edges_per_second = 0.0;  // m over both passes' time
};

/**
 * @brief A converged run. A paper's full score is s[p] + alpha; the scores
 * add up to 1.
 */
struct PageRankResult {
    std::vector<double> s;          // the part of each score that comes from citations
    double alpha = 0.0;             // the part every paper gets: teleporting, and dangling papers
    int iterations = 0;
    double final_change = 0.0;      // the last Δ, at most the tolerance
    std::vector<IterationStats> history;
    double seconds = 0.0;
};

/**
 * @brief The CSV header of iterations.csv, one column per IterationStats field.
 */
inline constexpr const char* ITERATIONS_CSV_HEADER =
    "iteration,l1_change,ratio,alpha,dangling_mass,mass_error,max_score,pass1_seconds,pass2_seconds,edges_per_second";

// The run checks (§1.2), separate so tests can reach the failures a correct
// run never produces. Each returns a description of the problem, or nothing.

// The total score Σs + n·α must stay within MASS_TOLERANCE of 1.
inline constexpr double MASS_TOLERANCE = 1e-9;
std::optional<std::string> mass_problem(double mass_error);

// Δ must be at most d times the previous Δ, apart from rounding, while the
// previous Δ is above CONTRACTION_FLOOR; below it, rounding dominates.
inline constexpr double CONTRACTION_FLOOR = 1e-12;
std::optional<std::string> contraction_problem(double previous_change, double change, double follow_prob);

/**
 * @brief Global PageRank by the α power method (docs/pagerank.md §1.2), with
 * a uniform teleport vector and dangling mass spread uniformly.
 *
 *     start:  s = 0, α = 1/n
 *     pass 1: c[u] = (s[u] + α) / out[u] if out[u] > 0, else δ += s[u] + α
 *             α' = (1 - d + d·δ) / n
 *     pass 2: s'[p] = d · Σ c[u] over the papers u citing p
 *             Δ += |(s'[p] + α') - (s[p] + α)|
 *     until Δ ≤ tolerance
 *
 * Before the first iteration, the offsets and every source id are checked,
 * so a corrupt graph fails instead of reading out of bounds. After each
 * iteration: the total score is 1 (mass_problem), Δ contracts
 * (contraction_problem), and every score is finite and not negative. The
 * iteration is logged, and appended to csv_path and flushed, before the checks
 * run, so a failed run leaves its record.
 *
 * Memory: s and c, n doubles each, plus the mapped graph.
 *
 * @param csv_path where to write iterations.csv; nullopt for none. Replaced if
 * it exists.
 * @return the converged scores
 * @throws std::invalid_argument if params are out of range
 * @throws std::runtime_error if the graph is corrupt, a check fails, or the
 * tolerance is not reached within max_iterations
 */
PageRankResult compute_pagerank(const GraphReader& graph, const PageRankParams& params,
                                const std::optional<std::filesystem::path>& csv_path = std::nullopt);

#endif
