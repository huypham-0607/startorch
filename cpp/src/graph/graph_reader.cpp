#include "startorch/graph/graph_reader.h"
#include "startorch/utils/file_header.h"

#include <cstring>
#include <format>
#include <stdexcept>
#include <string_view>

namespace fs = std::filesystem;
using file_format::FileHeader;

namespace {
    // Maps one data file and checks its header and element count.
    SafeFileMmap open_array(const fs::path& path, const char (&magic)[4], const std::uint32_t element_size,
                            const std::uint64_t count) {
        if (!fs::is_regular_file(path)) {
            throw std::runtime_error(std::format("Graph file {} is missing: rebuild the graph.", path.string()));
        }
        if (fs::file_size(path) < sizeof(FileHeader)) {
            throw std::runtime_error(std::format("Graph file {} is too short to hold its header.", path.string()));
        }
        SafeFileMmap file(path);
        FileHeader header;
        std::memcpy(&header, file.data(), sizeof(header));
        if (std::memcmp(header.magic, magic, sizeof(header.magic)) != 0) {
            throw std::runtime_error(std::format(
                "Graph file {} does not start with the magic number {}: it is not the file its name says.",
                path.string(), std::string_view(magic, 4)
            ));
        }
        if (header.version != graph_format::VERSION) {
            throw std::runtime_error(std::format(
                "Graph file {} has graph format {}, but this build reads format {}. Rebuild the graph.",
                path.string(), header.version, graph_format::VERSION
            ));
        }
        if (header.element_size != element_size || header.reserved != 0) {
            throw std::runtime_error(std::format(
                "Graph file {} stores {}-byte elements (reserved field {}), but this build reads {}-byte ones "
                "(reserved 0). A type in graph_types.h changed, or the file is corrupt: rebuild the graph.",
                path.string(), header.element_size, header.reserved, element_size
            ));
        }
        const std::uint64_t body = file.size() - sizeof(FileHeader);
        if (body % element_size != 0 || body / element_size != count) {
            throw std::runtime_error(std::format(
                "Graph file {} holds {} bytes after its header, but graph_meta.bin's counts need {} elements "
                "of {} bytes. The files do not belong together, or one is truncated: rebuild the graph.",
                path.string(), body, count, element_size
            ));
        }
        return file;
    }

    // The mapping is page-aligned and the header is 16 bytes, so every element
    // type is properly aligned.
    template <typename T>
    std::span<const T> body_of(const SafeFileMmap& file) {
        return {reinterpret_cast<const T*>(file.data() + sizeof(FileHeader)), (file.size() - sizeof(FileHeader)) / sizeof(T)};
    }

    graph_format::GraphMetadata read_checked_metadata(const fs::path& dir) {
        const graph_format::GraphMetadata meta = graph_format::read_graph_metadata(dir / graph_format::META_BIN);
        if (meta.n == 0 || meta.n > MAX_NODE_COUNT) {
            throw std::runtime_error(std::format(
                "{} says the graph has {} papers; a graph holds 1 to {}. Rebuild the graph.",
                (dir / graph_format::META_BIN).string(), meta.n, MAX_NODE_COUNT
            ));
        }
        return meta;
    }
}

GraphReader::GraphReader(const fs::path& dir) :
    graph_dir(dir),
    meta(read_checked_metadata(dir)),
    offsets_file(open_array(dir / graph_format::OFFSETS, graph_format::OFFSETS_MAGIC, sizeof(edge_t), meta.n + 1)),
    sources_file(open_array(dir / graph_format::SOURCES, graph_format::SOURCES_MAGIC, sizeof(node_t), meta.m)),
    out_degree_file(open_array(dir / graph_format::OUT_DEGREE, graph_format::OUT_DEGREE_MAGIC, sizeof(degree_t), meta.n))
{
    offset_values = body_of<edge_t>(offsets_file);
    source_values = body_of<node_t>(sources_file);
    degree_values = body_of<degree_t>(out_degree_file);
}
