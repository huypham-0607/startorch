#ifndef SCORE_FORMAT_H
#define SCORE_FORMAT_H

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <type_traits>

/**
 * @brief The layout of the PageRank score files (docs/pagerank.md §1.3), in
 * <index_root>/pagerank/:
 *
 *   pagerank.bin       float[n]              each paper's authority a = n·s, by mapped id
 *   pagerank_meta.bin  PageRankMetadata[1]   written last, only for a converged run
 *   pagerank_meta.txt  a human-readable copy of the metadata, never read back
 *   iterations.csv     the per-iteration log (§1.2)
 *
 * pagerank.bin and pagerank_meta.bin each start with a 16-byte FileHeader.
 * A file written under a temporary name and renamed uses its name plus
 * TMP_SUFFIX. The resets (python/src/startorch/graph/reset.py) remove the
 * files by these names.
 *
 * A paper's full score is (a + n_alpha) / n: uncited papers have a = 0, and
 * the average paper's full score times n is 1.
 *
 * All values are in the machine's byte order; every machine that builds or
 * serves these files is little-endian x86-64.
 */
namespace score_format {
    // The version of both binary files. Any layout change bumps it, and readers
    // reject other values.
    inline constexpr std::uint32_t VERSION = 1;

    inline constexpr const char* SCORES = "pagerank.bin";
    inline constexpr const char* META_BIN = "pagerank_meta.bin";
    inline constexpr const char* META_TXT = "pagerank_meta.txt";
    inline constexpr const char* ITERATIONS = "iterations.csv";
    inline constexpr const char* TMP_SUFFIX = ".tmp";

    inline constexpr char SCORES_MAGIC[4] = {'S', 'T', 'P', 'R'};
    inline constexpr char META_MAGIC[4]   = {'S', 'T', 'P', 'M'};

    /**
     * @brief pagerank_meta.bin's one record: the graph and lookup the scores
     * belong to, the settings, how the run ended, and what the reranker needs.
     *
     * Every field is 8 bytes, so the record has no padding and its layout is
     * the field order.
     */
    struct PageRankMetadata {
        // From graph_meta.bin.
        std::uint64_t n = 0;               // papers: the lookup's size
        std::uint64_t m = 0;               // the graph's edges
        std::int64_t first_raw_id = 0;     // the lookup's first raw id
        std::int64_t last_raw_id = 0;      // the lookup's last raw id

        // The settings.
        double follow_prob = 0.0;
        double tolerance = 0.0;
        std::uint64_t max_iterations = 0;

        // How the run ended.
        std::uint64_t iterations = 0;
        double final_change = 0.0;         // the last L1 change, at most tolerance
        double n_alpha = 0.0;              // n·α: every paper's full score is (a + n_alpha) / n

        // From the saved scores (summarize_scores).
        double kappa = 0.0;                // the median of the non-zero a values; 0 if there are none
        std::uint64_t nonzero = 0;         // papers with a > 0: the cited ones
        double max_score = 0.0;            // the largest a
    };
    static_assert(sizeof(PageRankMetadata) == 13 * 8 && std::is_trivially_copyable_v<PageRankMetadata>);
    static_assert(std::is_standard_layout_v<PageRankMetadata>);

    /**
     * @brief Why meta does not describe a finished, converged run, or nullopt
     * if it does: n is 1 to 2³², 1 ≤ iterations ≤ max_iterations,
     * final_change ≤ tolerance, and 1 - follow_prob ≤ n_alpha ≤ 1.
     */
    std::optional<std::string> metadata_problem(const PageRankMetadata& meta);

    /**
     * @brief Write pagerank_meta.txt, then pagerank_meta.bin, into dir.
     *
     * pagerank_meta.bin is a FileHeader then one PageRankMetadata. It is
     * written under a temporary name and renamed, so it either exists whole or
     * not at all.
     *
     * @throws std::runtime_error if either file cannot be written completely
     */
    void write_pagerank_metadata(const std::filesystem::path& dir, const PageRankMetadata& meta);

    /**
     * @brief Read pagerank_meta.bin, as stored: it does not check
     * metadata_problem (ScoreReader does).
     *
     * @param path the pagerank_meta.bin file
     * @throws std::runtime_error if the file is missing, has another magic,
     * version or record size, or is not exactly one record long; the message
     * says to rerun compute-pagerank
     */
    PageRankMetadata read_pagerank_metadata(const std::filesystem::path& path);
}

#endif
