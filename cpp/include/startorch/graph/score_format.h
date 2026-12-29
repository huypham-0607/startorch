#ifndef SCORE_FORMAT_H
#define SCORE_FORMAT_H

/**
 * @brief The PageRank score files' names (docs/pagerank.md §1.3), in
 * <index_root>/pagerank/.
 *
 * Only the names for now, so the resets (python/src/startorch/graph/reset.py)
 * and the writer share one list. The layout (magics, the metadata record)
 * comes with the score writer.
 *
 * A file written under a temporary name and renamed uses its name plus
 * TMP_SUFFIX, as graph_meta.bin does.
 */
namespace score_format {
    inline constexpr const char* SCORES = "pagerank.bin";
    inline constexpr const char* META_BIN = "pagerank_meta.bin";
    inline constexpr const char* META_TXT = "pagerank_meta.txt";
    inline constexpr const char* ITERATIONS = "iterations.csv";
    inline constexpr const char* TMP_SUFFIX = ".tmp";
}

#endif
