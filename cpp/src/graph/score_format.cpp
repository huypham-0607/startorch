#include "startorch/graph/score_format.h"
#include "startorch/graph/graph_types.h"
#include "startorch/utils/file_header.h"
#include "startorch/utils/file_io.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <stdexcept>

namespace fs = std::filesystem;

namespace score_format {

std::optional<std::string> metadata_problem(const PageRankMetadata& meta) {
    if (meta.n == 0 || meta.n > MAX_NODE_COUNT) {
        return std::format("it says the graph has {} papers; a graph holds 1 to {}", meta.n, MAX_NODE_COUNT);
    }
    if (meta.iterations == 0 || meta.iterations > meta.max_iterations) {
        return std::format("it records {} iterations with a cap of {}: not a finished run",
                           meta.iterations, meta.max_iterations);
    }
    if (!(meta.final_change <= meta.tolerance)) {
        return std::format("its final change {} is above the tolerance {}: the run did not converge",
                           meta.final_change, meta.tolerance);
    }
    // α' = (1 - d + d·δ) / n with 0 ≤ δ ≤ 1.
    const double low = 1.0 - meta.follow_prob;
    if (!(meta.follow_prob > 0.0 && meta.follow_prob < 1.0) || !(meta.n_alpha >= low * (1 - 1e-12) && meta.n_alpha <= 1.0 + 1e-12)) {
        return std::format("n_alpha is {}, outside 1 - follow_prob = {} to 1", meta.n_alpha, low);
    }
    return std::nullopt;
}

void write_pagerank_metadata(const fs::path& dir, const PageRankMetadata& meta) {
    // Human-readable copy, for inspection only - never read back.
    {
        SafeFile txt_file(dir / META_TXT, "w");
        const std::string text = std::format(
            "format_version={}\nn={}\nm={}\nfirst_raw_id={}\nlast_raw_id={}\n"
            "follow_prob={}\ntolerance={}\nmax_iterations={}\niterations={}\nfinal_change={}\n"
            "n_alpha={}\nkappa={}\nnonzero={}\nmax_score={}\n",
            VERSION, meta.n, meta.m, meta.first_raw_id, meta.last_raw_id,
            meta.follow_prob, meta.tolerance, meta.max_iterations, meta.iterations, meta.final_change,
            meta.n_alpha, meta.kappa, meta.nonzero, meta.max_score
        );
        if (std::fputs(text.c_str(), txt_file.get()) < 0) {
            throw std::runtime_error(std::format("Failed to write {}.", (dir / META_TXT).string()));
        }
        txt_file.close();
    }

    const fs::path final_path = dir / META_BIN;
    fs::path tmp_path = final_path;
    tmp_path += TMP_SUFFIX;
    {
        BufferedWriter out(tmp_path, MIN_BUF_SIZE);
        file_format::FileHeader header{};
        std::memcpy(header.magic, META_MAGIC, sizeof(header.magic));
        header.version = VERSION;
        header.element_size = sizeof(PageRankMetadata);
        header.reserved = 0;
        PageRankMetadata record = meta;
        out.write(header);
        out.write(record);
        out.close();
    }
    fs::rename(tmp_path, final_path);
}

PageRankMetadata read_pagerank_metadata(const fs::path& path) {
    if (!fs::is_regular_file(path)) {
        throw std::runtime_error(std::format(
            "{} does not exist: the scores are missing or unfinished. Run compute-pagerank.", path.string()));
    }
    const std::uintmax_t size = fs::file_size(path);
    constexpr std::uintmax_t expected = sizeof(file_format::FileHeader) + sizeof(PageRankMetadata);

    file_format::FileHeader header{};
    PageRankMetadata meta;
    SafeFile in(path, "rb");
    if (size < sizeof(header) || !in.fread(&header, sizeof(header), 1, false)
        || std::memcmp(header.magic, META_MAGIC, sizeof(header.magic)) != 0) {
        throw std::runtime_error(std::format(
            "{} is not a PageRank metadata file. Run compute-pagerank.", path.string()));
    }
    if (header.version != VERSION) {
        throw std::runtime_error(std::format(
            "{} has score format {}, but this build reads format {}. Run compute-pagerank.",
            path.string(), header.version, VERSION
        ));
    }
    if (header.element_size != sizeof(PageRankMetadata) || size != expected) {
        throw std::runtime_error(std::format(
            "{} is {} bytes with {}-byte records; score format {} metadata is {} bytes with {}-byte records. "
            "Run compute-pagerank.",
            path.string(), size, header.element_size, VERSION, expected, sizeof(PageRankMetadata)
        ));
    }
    in.fread(&meta, sizeof(meta), 1);
    return meta;
}

}
