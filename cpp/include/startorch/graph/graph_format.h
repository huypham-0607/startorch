#ifndef GRAPH_FORMAT_H
#define GRAPH_FORMAT_H

#include "startorch/graph/graph_types.h"
#include "startorch/utils/file_header.h"

#include <cstdint>
#include <filesystem>
#include <type_traits>

/**
 * @brief The layout of the citation graph's files (docs/pagerank.md §1.1).
 *
 * The graph is stored in CSC form, grouped by cited paper. Each file starts
 * with a 16-byte FileHeader, then a flat array of one element type:
 *
 *   offsets.bin     edge_t[n + 1]    paper p's citing papers are sources[offsets[p] .. offsets[p + 1])
 *   sources.bin     node_t[m]        citing paper ids, ascending within each cited paper
 *   out_degree.bin  degree_t[n]      each paper's references after cleaning; 0 means dangling
 *   graph_meta.bin  GraphMetadata[1] written last: a graph without it is unfinished
 *
 * graph_meta.txt is a human-readable copy of the metadata, never read back.
 *
 * Paper ids are mapped ids: positions in the profile's doc-id lookup. C++
 * never opens the lookup; the first and last raw ids in the metadata are
 * numbers Python passes in, for the quick id check it runs at load (§2).
 *
 * All values are in the machine's byte order; every machine that builds or
 * serves these files is little-endian x86-64.
 */
namespace graph_format {
    // The version of every graph file. Any layout change bumps it, and readers
    // reject other values.
    inline constexpr std::uint32_t VERSION = 1;

    inline constexpr const char* OFFSETS = "offsets.bin";
    inline constexpr const char* SOURCES = "sources.bin";
    inline constexpr const char* OUT_DEGREE = "out_degree.bin";
    inline constexpr const char* META_BIN = "graph_meta.bin";
    inline constexpr const char* META_TXT = "graph_meta.txt";

    inline constexpr char OFFSETS_MAGIC[4]    = {'S', 'T', 'G', 'O'};
    inline constexpr char SOURCES_MAGIC[4]    = {'S', 'T', 'G', 'S'};
    inline constexpr char OUT_DEGREE_MAGIC[4] = {'S', 'T', 'G', 'D'};
    inline constexpr char META_MAGIC[4]       = {'S', 'T', 'G', 'M'};

    /**
     * @brief What extraction (Python) read, kept and dropped. The same fields
     * as startorch.graph.extract.ReferenceCounts.
     *
     * The CSC build stores them in the metadata and checks them against the
     * bucket files: references are split exactly into outside, duplicates,
     * self-citations and edges; papers is n; edges is the number of pairs; and
     * papers_with_edges is the number of papers the build finds non-dangling.
     */
    struct ExtractionCounts {
        std::uint64_t files = 0;
        std::uint64_t papers = 0;
        std::uint64_t papers_with_references = 0;
        std::uint64_t papers_with_edges = 0;
        std::uint64_t references = 0;
        std::uint64_t outside = 0;
        std::uint64_t duplicates = 0;
        std::uint64_t self_citations = 0;
        std::uint64_t edges = 0;
    };

    /**
     * @brief graph_meta.bin's one record: the graph's size, the lookup it was
     * built from, and the report (§1.1).
     *
     * Every field is 8 bytes, so the record has no padding and its layout is
     * the field order.
     */
    struct GraphMetadata {
        std::uint64_t n = 0;                       // papers: the lookup's size
        std::uint64_t m = 0;                       // edges
        std::int64_t first_raw_id = 0;             // the lookup's first raw id
        std::int64_t last_raw_id = 0;              // the lookup's last raw id

        // From extraction, stored as given; the build checked them (ExtractionCounts).
        std::uint64_t files = 0;                   // corpus files read
        std::uint64_t references = 0;              // reference ids read
        std::uint64_t outside = 0;                 // dropped: the cited paper is not in the profile
        std::uint64_t duplicates = 0;              // dropped: listed again by the same paper
        std::uint64_t self_citations = 0;          // dropped: a paper citing itself
        std::uint64_t papers_with_references = 0;  // papers listing at least one reference

        // Counted by the build.
        std::uint64_t dangling = 0;                // papers with out-degree 0
        std::uint64_t uncited = 0;                 // papers with in-degree 0
        std::uint64_t max_in_degree = 0;
        std::uint64_t max_out_degree = 0;

        // Papers that listed references but kept none of them.
        std::uint64_t became_dangling() const { return papers_with_references - (n - dangling); }
    };
    static_assert(sizeof(GraphMetadata) == 14 * 8 && std::is_trivially_copyable_v<GraphMetadata>);
    static_assert(std::is_standard_layout_v<GraphMetadata>);

    /**
     * @brief Write graph_meta.txt, then graph_meta.bin, into dir.
     *
     * graph_meta.bin is a FileHeader then one GraphMetadata. It is written
     * under a temporary name and renamed, so it either exists whole or not at
     * all.
     *
     * @throws std::runtime_error if either file cannot be written completely
     */
    void write_graph_metadata(const std::filesystem::path& dir, const GraphMetadata& meta);

    /**
     * @brief Read graph_meta.bin.
     *
     * @param path the graph_meta.bin file
     * @throws std::runtime_error if the file is missing, has another magic,
     * version or record size, or is not exactly one record long; the message
     * says to rebuild the graph
     */
    GraphMetadata read_graph_metadata(const std::filesystem::path& path);
}

#endif
