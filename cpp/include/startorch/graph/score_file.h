#ifndef SCORE_FILE_H
#define SCORE_FILE_H

#include "startorch/graph/graph_format.h"
#include "startorch/graph/pagerank.h"
#include "startorch/graph/score_format.h"
#include "startorch/utils/file_io.h"

#include <cstdint>
#include <filesystem>
#include <span>

/**
 * @brief What the saved scores hold, for the metadata and its recount in
 * verify_pagerank.
 *
 * Only positive, finite values count as non-zero; NaN, infinite and negative
 * values are left out of every field (verify_pagerank reports them).
 */
struct ScoreSummary {
    std::uint64_t nonzero = 0;   // values > 0
    double max_score = 0.0;      // the largest value; 0 if none is positive
    double kappa = 0.0;          // the lower median of the positive values; 0 if there are none
    double total = 0.0;          // the sum of every finite value, in double
};

/**
 * @brief Summarize a score array: two sequential passes, constant memory.
 *
 * κ is exact: the value of rank ⌊(c - 1) / 2⌋ among the c positive values,
 * counted from the smallest, so it is always one of the scores. Positive
 * finite floats sort like their bit patterns, so it is found by two
 * 65,536-bucket histograms of those bits (high half, then low half) instead
 * of a sorted copy, which on full-en would be about 1 GB.
 */
ScoreSummary summarize_scores(std::span<const float> a);

/**
 * @brief Save a converged run's scores into out_dir (docs/pagerank.md §1.3).
 *
 * 1. Removes pagerank_meta.bin first, so nothing looks finished until the end.
 * 2. Writes pagerank.bin: a FileHeader, then a[p] = float(n · s[p]), under a
 *    temporary name, then renamed.
 * 3. Writes pagerank_meta.txt and pagerank_meta.bin last.
 *
 * Memory: n floats, besides result.
 *
 * @param graph the graph's metadata: n, m and the lookup's raw ids are copied
 * @param params the settings the run used
 * @param result a converged run on that graph
 * @return the metadata written
 * @throws std::invalid_argument if result does not fit graph, or did not
 * converge under params
 * @throws std::runtime_error if a file cannot be written
 */
score_format::PageRankMetadata write_scores(const std::filesystem::path& out_dir,
                                            const graph_format::GraphMetadata& graph,
                                            const PageRankParams& params, const PageRankResult& result);

/**
 * @brief Run PageRank on the graph in graph_dir and save the scores into
 * out_dir, with the per-iteration log in out_dir/iterations.csv.
 *
 * Creates out_dir if needed. A run that fails (a check, or the iteration cap)
 * throws before anything but iterations.csv is written.
 *
 * Memory: the mapped graph, s and c (n doubles each) while computing, then s
 * and n floats while saving.
 *
 * @throws as GraphReader, compute_pagerank and write_scores do
 */
score_format::PageRankMetadata compute_scores(const std::filesystem::path& graph_dir,
                                              const std::filesystem::path& out_dir, const PageRankParams& params);

/**
 * @brief A read-only, memory-mapped view of saved PageRank scores.
 *
 * Loading reads pagerank_meta.bin, rejects one that does not describe a
 * converged run (score_format::metadata_problem), then maps pagerank.bin and
 * checks its header and that it holds exactly n floats. The values are not
 * scanned; verify_pagerank does that.
 *
 * The scores are not checked against a lookup or a graph: C++ never opens the
 * lookup, and a server has no graph. Python runs the lookup check.
 *
 * Thread safety: immutable once constructed.
 */
class ScoreReader {
public:
    /**
     * @throws std::runtime_error if the metadata is missing, not this format
     * or not a converged run, or pagerank.bin is missing, mislabelled or the
     * wrong size
     */
    explicit ScoreReader(const std::filesystem::path& dir);

    ScoreReader(const ScoreReader&) = delete;
    ScoreReader& operator=(const ScoreReader&) = delete;

    const std::filesystem::path& dir() const { return score_dir; }
    const score_format::PageRankMetadata& metadata() const { return meta; }
    std::span<const float> scores() const { return values; }  // n

private:
    std::filesystem::path score_dir;
    score_format::PageRankMetadata meta;
    SafeFileMmap scores_file;
    std::span<const float> values;
};

#endif
