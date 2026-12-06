#include "startorch/graph/graph_format.h"
#include "startorch/utils/file_io.h"

#include <cstdio>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace graph_format {

void write_graph_metadata(const fs::path& dir, const GraphMetadata& meta) {
    // Human-readable copy, for inspection only - never read back.
    {
        SafeFile txt_file(dir / META_TXT, "w");
        const std::string text = std::format(
            "format_version={}\nn={}\nm={}\nfirst_raw_id={}\nlast_raw_id={}\n"
            "files={}\nreferences={}\noutside={}\nduplicates={}\nself_citations={}\n"
            "papers_with_references={}\npapers_with_edges={}\ndangling={}\nbecame_dangling={}\n"
            "uncited={}\nmax_in_degree={}\nmax_out_degree={}\n",
            VERSION, meta.n, meta.m, meta.first_raw_id, meta.last_raw_id,
            meta.files, meta.references, meta.outside, meta.duplicates, meta.self_citations,
            meta.papers_with_references, meta.n - meta.dangling, meta.dangling, meta.became_dangling(),
            meta.uncited, meta.max_in_degree, meta.max_out_degree
        );
        if (std::fputs(text.c_str(), txt_file.get()) < 0) {
            throw std::runtime_error(std::format("Failed to write {}.", (dir / META_TXT).string()));
        }
        txt_file.close();
    }

    const fs::path final_path = dir / META_BIN;
    fs::path tmp_path = final_path;
    tmp_path += ".tmp";
    {
        BufferedWriter out(tmp_path, MIN_BUF_SIZE);
        file_format::FileHeader header{};
        std::memcpy(header.magic, META_MAGIC, sizeof(header.magic));
        header.version = VERSION;
        header.element_size = sizeof(GraphMetadata);
        header.reserved = 0;
        GraphMetadata record = meta;
        out.write(header);
        out.write(record);
        out.close();
    }
    fs::rename(tmp_path, final_path);
}

GraphMetadata read_graph_metadata(const fs::path& path) {
    if (!fs::is_regular_file(path)) {
        throw std::runtime_error(std::format("{} does not exist: the graph is missing or unfinished. Run build-graph.",
                                             path.string()));
    }
    const std::uintmax_t size = fs::file_size(path);
    constexpr std::uintmax_t expected = sizeof(file_format::FileHeader) + sizeof(GraphMetadata);

    file_format::FileHeader header{};
    GraphMetadata meta;
    SafeFile in(path, "rb");
    if (size < sizeof(header) || !in.fread(&header, sizeof(header), 1, false)
        || std::memcmp(header.magic, META_MAGIC, sizeof(header.magic)) != 0) {
        throw std::runtime_error(std::format("{} is not a graph metadata file. Rebuild the graph.", path.string()));
    }
    if (header.version != VERSION) {
        throw std::runtime_error(std::format(
            "{} has graph format {}, but this build reads format {}. Rebuild the graph.",
            path.string(), header.version, VERSION
        ));
    }
    if (header.element_size != sizeof(GraphMetadata) || size != expected) {
        throw std::runtime_error(std::format(
            "{} is {} bytes with {}-byte records; graph format {} metadata is {} bytes with {}-byte records. "
            "Rebuild the graph.",
            path.string(), size, header.element_size, VERSION, expected, sizeof(GraphMetadata)
        ));
    }
    in.fread(&meta, sizeof(meta), 1);
    return meta;
}

}
