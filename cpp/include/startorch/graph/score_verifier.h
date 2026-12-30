#ifndef SCORE_VERIFIER_H
#define SCORE_VERIFIER_H

#include "startorch/graph/score_format.h"
#include "startorch/utils/verify_check.h"

#include <filesystem>
#include <vector>

/**
 * @brief What verify_pagerank found. checks lists the checks that ran, in
 * order: only "files" when the scores do not load (loaded is false).
 */
struct ScoreVerifyReport {
    std::filesystem::path dir;
    bool loaded = false;
    score_format::PageRankMetadata metadata;  // valid only when loaded
    std::vector<VerifyCheck> checks;
    double seconds = 0.0;

    bool ok() const;
};

/**
 * @brief Check saved PageRank scores (docs/pagerank.md §3.1), without the
 * graph, so it also runs on the server. compute-pagerank runs it; run it
 * again after every copy to another machine.
 *
 * 1. files: pagerank_meta.bin loads, has this format and describes a
 *    converged run; pagerank.bin's header and size match n (ScoreReader).
 *    Failed once; nothing else runs after it.
 * 2. values: every a is finite and not negative. Failed once per paper.
 * 3. total: the scores add up to 1, |Σa / n + n·α - 1| ≤ TOTAL_TOLERANCE,
 *    over the finite values. Failed once.
 * 4. report: the metadata's nonzero, max_score and kappa match a recount
 *    (summarize_scores). Failed once per field.
 *
 * The lookup check (n and the first and last raw ids against doc_ids.bin)
 * runs in Python: C++ never opens the lookup.
 *
 * Two sequential passes over pagerank.bin; constant memory beyond the mapping.
 *
 * Never throws for broken scores: problems go in the report.
 */
ScoreVerifyReport verify_pagerank(const std::filesystem::path& dir);

// float32 rounding of each a, summed over n papers, stays far below this.
inline constexpr double TOTAL_TOLERANCE = 1e-6;

#endif
