#ifndef GRAPH_READER_H
#define GRAPH_READER_H

#include "startorch/graph/graph_format.h"
#include "startorch/graph/graph_types.h"
#include "startorch/utils/file_io.h"

#include <filesystem>
#include <span>

/**
 * @brief A read-only, memory-mapped view of a finished citation graph
 * (docs/pagerank.md §1.1).
 *
 * Loading reads graph_meta.bin, then maps offsets.bin, sources.bin and
 * out_degree.bin, and checks each file's header (magic, version, element
 * size, reserved 0) and element count against n and m. That is a fixed amount
 * of work per file, not a scan: the arrays stay on disk, and the kernel reads
 * in the pages that are touched.
 *
 * The contents are not checked here: an offset can still point past the end
 * of sources. verify_graph checks every value; the build runs it, and so does
 * verify-graph after a copy.
 *
 * Thread safety: immutable once constructed; every method is const and only
 * reads mapped memory.
 */
class GraphReader {
public:
    /**
     * @throws std::runtime_error if graph_meta.bin is missing or not this
     * format, or a data file is missing, mislabelled or the wrong size
     */
    explicit GraphReader(const std::filesystem::path& dir);

    GraphReader(const GraphReader&) = delete;
    GraphReader& operator=(const GraphReader&) = delete;

    const std::filesystem::path& dir() const { return graph_dir; }
    const graph_format::GraphMetadata& metadata() const { return meta; }

    std::span<const edge_t> offsets() const { return offset_values; }        // n + 1
    std::span<const node_t> sources() const { return source_values; }        // m
    std::span<const degree_t> out_degree() const { return degree_values; }   // n

private:
    std::filesystem::path graph_dir;
    graph_format::GraphMetadata meta;

    SafeFileMmap offsets_file;
    SafeFileMmap sources_file;
    SafeFileMmap out_degree_file;

    std::span<const edge_t> offset_values;
    std::span<const node_t> source_values;
    std::span<const degree_t> degree_values;
};

#endif
