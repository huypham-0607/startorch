#include "startorch/graph/score_file.h"
#include "startorch/graph/graph_reader.h"
#include "startorch/utils/file_header.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <stdexcept>
#include <memory>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using file_format::FileHeader;
using score_format::PageRankMetadata;

namespace {
    bool positive(const float x) { return x > 0.0f && std::isfinite(x); }

    // The bucket holding rank `rank` (0-based) among the counted values, and
    // how many counted values lie in the buckets below it.
    std::pair<std::uint32_t, std::uint64_t> bucket_of_rank(const std::array<std::uint64_t, 1 << 16>& counts,
                                                           std::uint64_t rank) {
        std::uint64_t below = 0;
        for (std::uint32_t b = 0;; ++b) {
            if (rank < below + counts[b]) return {b, below};
            below += counts[b];
        }
    }
}

ScoreSummary summarize_scores(const std::span<const float> a) {
    ScoreSummary summary;
    // Pass 1: counts, the largest value, the total, and a histogram of the
    // positive values' high 16 bits.
    auto counts = std::make_unique<std::array<std::uint64_t, 1 << 16>>();
    counts->fill(0);
    float max_score = 0.0f;
    for (const float x : a) {
        if (std::isfinite(x)) summary.total += x;
        if (!positive(x)) continue;
        ++summary.nonzero;
        max_score = std::max(max_score, x);
        ++(*counts)[std::bit_cast<std::uint32_t>(x) >> 16];
    }
    summary.max_score = max_score;
    if (summary.nonzero == 0) return summary;

    // Pass 2: within the high bucket holding the median, a histogram of the
    // low 16 bits.
    const std::uint64_t rank = (summary.nonzero - 1) / 2;
    const auto [high, below] = bucket_of_rank(*counts, rank);
    counts->fill(0);
    for (const float x : a) {
        if (!positive(x)) continue;
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(x);
        if ((bits >> 16) == high) ++(*counts)[bits & 0xFFFF];
    }
    const std::uint32_t low = bucket_of_rank(*counts, rank - below).first;
    summary.kappa = std::bit_cast<float>((high << 16) | low);
    return summary;
}

PageRankMetadata write_scores(const fs::path& out_dir, const graph_format::GraphMetadata& graph,
                              const PageRankParams& params, const PageRankResult& result) {
    params.validate();
    if (result.s.size() != graph.n) {
        throw std::invalid_argument(std::format(
            "The scores hold {} papers, but the graph has n = {}.", result.s.size(), graph.n));
    }
    if (result.iterations < 1 || result.iterations > params.max_iterations || !(result.final_change <= params.tolerance)) {
        throw std::invalid_argument(std::format(
            "The run took {} iterations to a change of {}, so it did not converge under a cap of {} and a "
            "tolerance of {}: no scores are written for it.",
            result.iterations, result.final_change, params.max_iterations, params.tolerance
        ));
    }
    fs::create_directories(out_dir);
    fs::remove(out_dir / score_format::META_BIN);

    const double n = static_cast<double>(graph.n);
    std::vector<float> a(graph.n);
    for (std::uint64_t p = 0; p < graph.n; ++p) a[p] = static_cast<float>(n * result.s[p]);
    const ScoreSummary summary = summarize_scores(a);

    const fs::path final_path = out_dir / score_format::SCORES;
    fs::path tmp_path = final_path;
    tmp_path += score_format::TMP_SUFFIX;
    {
        BufferedWriter out(tmp_path);
        FileHeader header{};
        std::memcpy(header.magic, score_format::SCORES_MAGIC, sizeof(header.magic));
        header.version = score_format::VERSION;
        header.element_size = sizeof(float);
        header.reserved = 0;
        out.write(header);
        out.fwrite(a.data(), sizeof(float), a.size());
        out.close();
    }
    fs::rename(tmp_path, final_path);

    PageRankMetadata meta;
    meta.n = graph.n;
    meta.m = graph.m;
    meta.first_raw_id = graph.first_raw_id;
    meta.last_raw_id = graph.last_raw_id;
    meta.follow_prob = params.follow_prob;
    meta.tolerance = params.tolerance;
    meta.max_iterations = static_cast<std::uint64_t>(params.max_iterations);
    meta.iterations = static_cast<std::uint64_t>(result.iterations);
    meta.final_change = result.final_change;
    meta.n_alpha = n * result.alpha;
    meta.kappa = summary.kappa;
    meta.nonzero = summary.nonzero;
    meta.max_score = summary.max_score;
    if (const auto problem = score_format::metadata_problem(meta)) {
        throw std::invalid_argument(std::format("The run's metadata is not valid: {}.", *problem));
    }
    score_format::write_pagerank_metadata(out_dir, meta);
    return meta;
}

PageRankMetadata compute_scores(const fs::path& graph_dir, const fs::path& out_dir, const PageRankParams& params) {
    params.validate();
    const GraphReader graph(graph_dir);
    fs::create_directories(out_dir);
    const PageRankResult result = compute_pagerank(graph, params, out_dir / score_format::ITERATIONS);

    const auto start = std::chrono::steady_clock::now();
    const PageRankMetadata meta = write_scores(out_dir, graph.metadata(), params, result);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    Logger logger(__FILE_NAME__, Logger::INFO);
    logger.log(std::format(
        "Saved the scores in {} in {:.1f} s: {} papers with a > 0, largest a {:.6g}, kappa {:.6g}, n*alpha {:.6f}.",
        out_dir.string(), seconds, meta.nonzero, meta.max_score, meta.kappa, meta.n_alpha
    ));
    return meta;
}

namespace {
    PageRankMetadata read_checked_metadata(const fs::path& dir) {
        const fs::path path = dir / score_format::META_BIN;
        const PageRankMetadata meta = score_format::read_pagerank_metadata(path);
        if (const auto problem = score_format::metadata_problem(meta)) {
            throw std::runtime_error(std::format("{} is not a converged run: {}. Run compute-pagerank.",
                                                 path.string(), *problem));
        }
        return meta;
    }

    SafeFileMmap open_scores(const fs::path& path, const std::uint64_t n) {
        if (!fs::is_regular_file(path)) {
            throw std::runtime_error(std::format("Score file {} is missing: run compute-pagerank.", path.string()));
        }
        if (fs::file_size(path) < sizeof(FileHeader)) {
            throw std::runtime_error(std::format("Score file {} is too short to hold its header.", path.string()));
        }
        SafeFileMmap file(path);
        FileHeader header;
        std::memcpy(&header, file.data(), sizeof(header));
        if (std::memcmp(header.magic, score_format::SCORES_MAGIC, sizeof(header.magic)) != 0) {
            throw std::runtime_error(std::format(
                "Score file {} does not start with the magic number {}: it is not the file its name says.",
                path.string(), std::string_view(score_format::SCORES_MAGIC, 4)
            ));
        }
        if (header.version != score_format::VERSION) {
            throw std::runtime_error(std::format(
                "Score file {} has score format {}, but this build reads format {}. Run compute-pagerank.",
                path.string(), header.version, score_format::VERSION
            ));
        }
        if (header.element_size != sizeof(float) || header.reserved != 0) {
            throw std::runtime_error(std::format(
                "Score file {} stores {}-byte elements (reserved field {}), but this build reads {}-byte floats "
                "(reserved 0). The file is corrupt: run compute-pagerank.",
                path.string(), header.element_size, header.reserved, sizeof(float)
            ));
        }
        const std::uint64_t body = file.size() - sizeof(FileHeader);
        if (body != n * sizeof(float)) {
            throw std::runtime_error(std::format(
                "Score file {} holds {} bytes after its header, but pagerank_meta.bin's n = {} needs {}. "
                "The files do not belong together, or one is truncated: run compute-pagerank.",
                path.string(), body, n, n * sizeof(float)
            ));
        }
        return file;
    }
}

ScoreReader::ScoreReader(const fs::path& dir) :
    score_dir(dir),
    meta(read_checked_metadata(dir)),
    scores_file(open_scores(dir / score_format::SCORES, meta.n))
{
    // The mapping is page-aligned and the header is 16 bytes.
    values = {reinterpret_cast<const float*>(scores_file.data() + sizeof(FileHeader)), meta.n};
}
