#ifndef CSC_BUILDER_H
#define CSC_BUILDER_H

#include "startorch/graph/graph_format.h"

#include <cstdint>
#include <filesystem>
#include <vector>

// The largest bucket file the build accepts. The build holds one bucket in
// memory at a time, so this bounds its memory next to out_degree's n × 4 bytes.
// A larger bucket means the extraction needs more buckets.
inline constexpr std::uint64_t DEFAULT_MAX_BUCKET_BYTES = std::uint64_t(2) << 30;

/**
 * @brief Everything the CSC build needs from extraction (Python).
 *
 * Bucket file i holds (cited, citing) pairs of node_t, cited first, whose
 * cited id is in [i × bucket_width, (i + 1) × bucket_width). The pairs within
 * a file are in any order.
 */
struct CscBuildInput {
    std::vector<std::filesystem::path> bucket_files;  // in id order, ⌈n / bucket_width⌉ of them
    std::uint64_t bucket_width = 0;
    std::uint64_t n = 0;                               // papers: the lookup's size
    std::int64_t first_raw_id = 0;                     // stored in the metadata only
    std::int64_t last_raw_id = 0;
    graph_format::ExtractionCounts counts;             // stored in the metadata, and checked
    std::uint64_t max_bucket_bytes = DEFAULT_MAX_BUCKET_BYTES;
};

/**
 * @brief Check a build's input without writing or deleting anything.
 *
 * Checks that n is 1 to MAX_NODE_COUNT; the bucket files cover [0, n) at
 * bucket_width; each exists, holds whole pairs and is at most
 * max_bucket_bytes; the raw ids are in order; and the counts agree with each
 * other and with the files (ExtractionCounts).
 *
 * @throws std::invalid_argument naming the first problem found
 */
void validate_csc_input(const CscBuildInput& input);

/**
 * @brief Build the citation graph's CSC files in out_dir from the bucket
 * files (docs/pagerank.md §1.1).
 *
 * 1. validate_csc_input. A bad input fails here, with out_dir untouched.
 * 2. Remove the graph files in out_dir, graph_meta.bin first, so a build that
 *    stops at any later point never leaves a graph that looks finished. Other
 *    files, and the bucket files, are left alone.
 * 3. One bucket at a time, in id order: read it, sort it by (cited, citing),
 *    and append to offsets.bin and sources.bin. Out-degrees are counted in
 *    memory and written at the end.
 * 4. Write graph_meta.txt, then graph_meta.bin.
 *
 * A pair in the wrong bucket, a citing id of n or more, a self-citation or a
 * repeated pair means extraction has a bug: the build fails, naming it. So
 * does a papers_with_edges count that does not match the graph. A failed
 * build removes the graph files it wrote.
 *
 * Memory: the largest bucket file, plus n × 4 bytes of out-degrees.
 *
 * @return the metadata written
 * @throws std::invalid_argument if the input is invalid (nothing is deleted)
 * @throws std::runtime_error if a bucket file breaks the rules above, or a
 * file cannot be read or written
 */
graph_format::GraphMetadata build_csc(const CscBuildInput& input, const std::filesystem::path& out_dir);

#endif
