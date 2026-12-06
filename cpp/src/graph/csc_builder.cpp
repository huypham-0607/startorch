#include "startorch/graph/csc_builder.h"
#include "startorch/graph/graph_types.h"
#include "startorch/utils/file_io.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using graph_format::GraphMetadata;

namespace {
    // A bucket record is two node_t, cited first, little-endian: read as one
    // 64-bit value, cited is the low half.
    static_assert(std::endian::native == std::endian::little);
    constexpr std::uint64_t PAIR_BYTES = 2 * sizeof(node_t);
    static_assert(PAIR_BYTES == sizeof(std::uint64_t));

    // Elements gathered before each write to a BufferedWriter.
    constexpr size_t CHUNK = size_t(1) << 20;

    void write_header(BufferedWriter& out, const char (&magic)[4], const std::uint32_t element_size) {
        file_format::FileHeader header{};
        std::memcpy(header.magic, magic, sizeof(header.magic));
        header.version = graph_format::VERSION;
        header.element_size = element_size;
        header.reserved = 0;
        out.write(header);
    }

    // A header, then values appended one at a time, written a chunk at a time.
    template <typename T>
    class ArrayWriter {
    public:
        ArrayWriter(const fs::path& path, const char (&magic)[4]) : out(path) {
            write_header(out, magic, sizeof(T));
            chunk.reserve(CHUNK);
        }
        void push(const T value) {
            chunk.push_back(value);
            if (chunk.size() == CHUNK) flush();
        }
        void append(const std::vector<T>& values) {
            flush();
            out.fwrite(values.data(), sizeof(T), values.size());
        }
        void close() {
            flush();
            out.close();
        }
    private:
        BufferedWriter out;
        std::vector<T> chunk;
        void flush() {
            out.fwrite(chunk.data(), sizeof(T), chunk.size());
            chunk.clear();
        }
    };

    // Every file a build writes, graph_meta.bin first: once it is gone the
    // graph no longer loads.
    std::vector<fs::path> graph_files_in(const fs::path& out_dir) {
        fs::path meta_tmp = out_dir / graph_format::META_BIN;
        meta_tmp += ".tmp";
        return {
            out_dir / graph_format::META_BIN, meta_tmp, out_dir / graph_format::META_TXT,
            out_dir / graph_format::OFFSETS, out_dir / graph_format::SOURCES, out_dir / graph_format::OUT_DEGREE,
        };
    }

    size_t remove_graph_files(const fs::path& out_dir) {
        size_t removed = 0;
        for (const fs::path& path : graph_files_in(out_dir)) removed += fs::remove(path) ? 1 : 0;
        return removed;
    }

    // After a failed build: best effort, so the build's own error is the one raised.
    void remove_graph_files_quietly(const fs::path& out_dir) noexcept {
        std::error_code ignored;
        for (const fs::path& path : graph_files_in(out_dir)) fs::remove(path, ignored);
    }

    std::string pair_text(const std::uint64_t key) {
        return std::format("(cited {}, citing {})", key >> 32, static_cast<node_t>(key));
    }

    // Reads bucket file `path` into keys, each pair as (cited << 32) | citing,
    // so sorting the keys sorts by cited, then citing.
    void read_bucket(const fs::path& path, std::vector<std::uint64_t>& keys) {
        keys.resize(fs::file_size(path) / PAIR_BYTES);
        if (!keys.empty()) {
            SafeFile in(path, "rb");
            in.fread(keys.data(), PAIR_BYTES, keys.size());
        }
        for (std::uint64_t& key : keys) key = std::rotl(key, 32);
    }

    // What the build counts, apart from what it writes.
    struct Tally {
        std::uint64_t uncited = 0;
        std::uint64_t max_in_degree = 0;
        std::uint64_t largest_bucket = 0;
    };

    // Steps 3 and the out-degree file. Every writer is local, so a failure
    // closes them all before the caller removes the files.
    void write_arrays(const CscBuildInput& input, const fs::path& out_dir, std::vector<degree_t>& out_degree, Tally& tally) {
        Logger logger(__FILE_NAME__, Logger::INFO);
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t n = input.n;
        const size_t buckets = input.bucket_files.size();

        ArrayWriter<edge_t> offsets(out_dir / graph_format::OFFSETS, graph_format::OFFSETS_MAGIC);
        ArrayWriter<node_t> sources(out_dir / graph_format::SOURCES, graph_format::SOURCES_MAGIC);
        std::vector<std::uint64_t> keys;
        edge_t written = 0;

        for (size_t b = 0; b < buckets; ++b) {
            const fs::path& path = input.bucket_files[b];
            const std::uint64_t lo = b * input.bucket_width;
            const std::uint64_t hi = std::min(n, lo + input.bucket_width);
            read_bucket(path, keys);
            std::sort(keys.begin(), keys.end());
            tally.largest_bucket = std::max<std::uint64_t>(tally.largest_bucket, keys.size());

            if (!keys.empty() && ((keys.front() >> 32) < lo || (keys.back() >> 32) >= hi)) {
                const std::uint64_t bad = (keys.front() >> 32) < lo ? keys.front() : keys.back();
                throw std::runtime_error(std::format(
                    "Bucket file {} holds {}, but its cited ids must be in [{}, {}). Extraction has a bug.",
                    path.string(), pair_text(bad), lo, hi
                ));
            }

            size_t i = 0;
            for (std::uint64_t cited = lo; cited < hi; ++cited) {
                offsets.push(written + i);
                const size_t first = i;
                for (; i < keys.size() && (keys[i] >> 32) == cited; ++i) {
                    const node_t citing = static_cast<node_t>(keys[i]);
                    if (i > first && keys[i] == keys[i - 1]) {
                        throw std::runtime_error(std::format(
                            "Bucket file {} holds {} more than once. Extraction has a bug: it removes duplicates.",
                            path.string(), pair_text(keys[i])
                        ));
                    }
                    if (citing >= n) {
                        throw std::runtime_error(std::format(
                            "Bucket file {} holds {}, but the graph has {} papers. Extraction has a bug.",
                            path.string(), pair_text(keys[i]), n
                        ));
                    }
                    if (citing == cited) {
                        throw std::runtime_error(std::format(
                            "Bucket file {} holds the self-citation {}. Extraction has a bug: it removes them.",
                            path.string(), pair_text(keys[i])
                        ));
                    }
                    // Cannot happen while repeated pairs are rejected and n fits node_t: a paper then
                    // cites at most n - 1 others. Kept so a change to either fails here, not by wrapping.
                    if (out_degree[citing] == std::numeric_limits<degree_t>::max()) {
                        throw std::runtime_error(std::format(
                            "Paper {} cites more than {} papers, more than degree_t holds.",
                            citing, std::numeric_limits<degree_t>::max()
                        ));
                    }
                    ++out_degree[citing];
                    sources.push(citing);
                }
                const std::uint64_t in_degree = i - first;
                tally.max_in_degree = std::max(tally.max_in_degree, in_degree);
                if (in_degree == 0) ++tally.uncited;
            }
            written += keys.size();

            if ((b + 1) % 32 == 0 || b + 1 == buckets) {
                const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                logger.log(std::format("Sorted {}/{} buckets, {} edges, {:.1f} s.", b + 1, buckets, written, seconds));
            }
        }
        offsets.push(written);
        offsets.close();
        sources.close();

        ArrayWriter<degree_t> degrees(out_dir / graph_format::OUT_DEGREE, graph_format::OUT_DEGREE_MAGIC);
        degrees.append(out_degree);
        degrees.close();
    }
}

void validate_csc_input(const CscBuildInput& input) {
    const std::uint64_t n = input.n;
    const graph_format::ExtractionCounts& c = input.counts;
    auto fail = [](const std::string& message) { throw std::invalid_argument(message); };

    if (n == 0) fail("The graph has no papers: n is 0.");
    if (n > MAX_NODE_COUNT) {
        fail(std::format(
            "The graph would have {} papers, but stores paper ids as uint32, which holds {} (docs/pagerank.md §1.1).",
            n, MAX_NODE_COUNT
        ));
    }
    if (input.bucket_width == 0) fail("bucket_width is 0.");
    const std::uint64_t buckets = (n - 1) / input.bucket_width + 1;
    if (input.bucket_files.size() != buckets) {
        fail(std::format(
            "{} papers in buckets of {} ids need {} bucket files, but {} were given.",
            n, input.bucket_width, buckets, input.bucket_files.size()
        ));
    }
    if (n == 1 ? input.first_raw_id != input.last_raw_id : input.first_raw_id >= input.last_raw_id) {
        fail(std::format(
            "The lookup's first and last raw ids, {} and {}, are out of order for {} papers.",
            input.first_raw_id, input.last_raw_id, n
        ));
    }

    std::uint64_t pairs = 0;
    for (const fs::path& path : input.bucket_files) {
        if (!fs::is_regular_file(path)) fail(std::format("Bucket file {} does not exist.", path.string()));
        const std::uint64_t bytes = fs::file_size(path);
        if (bytes % PAIR_BYTES != 0) {
            fail(std::format("Bucket file {} is {} bytes, not a whole number of {}-byte pairs.",
                             path.string(), bytes, PAIR_BYTES));
        }
        if (bytes > input.max_bucket_bytes) {
            fail(std::format(
                "Bucket file {} is {} bytes, over the limit of {}. Extract with more buckets.",
                path.string(), bytes, input.max_bucket_bytes
            ));
        }
        pairs += bytes / PAIR_BYTES;
    }

    if (c.papers != n) fail(std::format("Extraction read {} papers, but the graph has {}.", c.papers, n));
    if (c.edges != pairs) {
        fail(std::format("Extraction kept {} edges, but the bucket files hold {} pairs.", c.edges, pairs));
    }
    if (c.outside + c.duplicates + c.self_citations + c.edges != c.references) {
        fail(std::format(
            "Extraction's counts do not add up: {} outside + {} duplicates + {} self-citations + {} edges != {} references.",
            c.outside, c.duplicates, c.self_citations, c.edges, c.references
        ));
    }
    if (c.papers_with_edges > c.papers_with_references || c.papers_with_references > c.papers
        || c.papers_with_edges > c.edges) {
        fail(std::format(
            "Extraction's paper counts are inconsistent: {} with edges, {} with references, {} papers, {} edges.",
            c.papers_with_edges, c.papers_with_references, c.papers, c.edges
        ));
    }
}

GraphMetadata build_csc(const CscBuildInput& input, const fs::path& out_dir) {
    validate_csc_input(input);
    Logger logger(__FILE_NAME__, Logger::INFO);
    const auto start = std::chrono::steady_clock::now();

    fs::create_directories(out_dir);
    if (const size_t removed = remove_graph_files(out_dir); removed > 0) {
        logger.log(std::format("Removed {} files of an earlier graph in {}, metadata first.", removed, out_dir.string()));
    }
    logger.log(std::format(
        "Building the CSC in {}: {} papers, {} edges, {} bucket files of {} ids.",
        out_dir.string(), input.n, input.counts.edges, input.bucket_files.size(), input.bucket_width
    ));

    try {
        std::vector<degree_t> out_degree(input.n, 0);
        Tally tally;
        write_arrays(input, out_dir, out_degree, tally);

        GraphMetadata meta;
        meta.n = input.n;
        meta.m = input.counts.edges;
        meta.first_raw_id = input.first_raw_id;
        meta.last_raw_id = input.last_raw_id;
        meta.files = input.counts.files;
        meta.references = input.counts.references;
        meta.outside = input.counts.outside;
        meta.duplicates = input.counts.duplicates;
        meta.self_citations = input.counts.self_citations;
        meta.papers_with_references = input.counts.papers_with_references;
        meta.dangling = static_cast<std::uint64_t>(std::count(out_degree.begin(), out_degree.end(), degree_t{0}));
        meta.uncited = tally.uncited;
        meta.max_in_degree = tally.max_in_degree;
        meta.max_out_degree = *std::max_element(out_degree.begin(), out_degree.end());

        if (input.n - meta.dangling != input.counts.papers_with_edges) {
            throw std::runtime_error(std::format(
                "Extraction found {} papers with edges, but the bucket files have {}. Extraction has a bug.",
                input.counts.papers_with_edges, input.n - meta.dangling
            ));
        }

        write_graph_metadata(out_dir, meta);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        logger.log(std::format(
            "Built the CSC in {:.1f} s: {} papers, {} edges, {} dangling, {} uncited, largest in-degree {}, "
            "largest out-degree {}, largest bucket {} pairs ({:.1f} MiB).",
            seconds, meta.n, meta.m, meta.dangling, meta.uncited, meta.max_in_degree, meta.max_out_degree,
            tally.largest_bucket, static_cast<double>(tally.largest_bucket * PAIR_BYTES) / (1 << 20)
        ));
        return meta;
    } catch (...) {
        remove_graph_files_quietly(out_dir);
        throw;
    }
}
