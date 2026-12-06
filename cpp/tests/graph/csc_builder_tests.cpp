#include "startorch/graph/csc_builder.h"
#include "startorch/graph/graph_format.h"
#include "startorch/graph/graph_types.h"
#include "startorch/utils/file_header.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using graph_format::GraphMetadata;

namespace {
    using Pair = std::pair<node_t, node_t>;  // (cited, citing)

    fs::path make_temp_dir() {
        std::random_device rd;
        for (int i = 0; i < 100; ++i) {
            fs::path dir = fs::temp_directory_path() / ("startorch_csc_builder_" + std::to_string(rd()));
            if (fs::create_directory(dir)) return dir;
        }
        throw std::runtime_error("Could not create a temporary directory.");
    }

    std::vector<unsigned char> read_bytes(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    void write_bytes(const fs::path& path, const void* data, size_t size) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    }

    // A graph file's elements, after checking its header.
    template <typename T>
    std::vector<T> read_array(const fs::path& path, const char (&magic)[4]) {
        const std::vector<unsigned char> bytes = read_bytes(path);
        file_format::FileHeader header{};
        EXPECT_GE(bytes.size(), sizeof(header)) << path;
        if (bytes.size() < sizeof(header)) return {};
        std::memcpy(&header, bytes.data(), sizeof(header));
        EXPECT_EQ(std::memcmp(header.magic, magic, 4), 0) << path;
        EXPECT_EQ(header.version, graph_format::VERSION) << path;
        EXPECT_EQ(header.element_size, sizeof(T)) << path;
        EXPECT_EQ(header.reserved, 0u) << path;
        EXPECT_EQ((bytes.size() - sizeof(header)) % sizeof(T), 0u) << path;
        std::vector<T> values((bytes.size() - sizeof(header)) / sizeof(T));
        if (!values.empty()) std::memcpy(values.data(), bytes.data() + sizeof(header), values.size() * sizeof(T));
        return values;
    }

    struct Csc {
        std::vector<edge_t> offsets;
        std::vector<node_t> sources;
        std::vector<degree_t> out_degree;
    };

    // The simplest correct build: sort every pair at once.
    Csc reference_csc(const std::uint64_t n, std::vector<Pair> pairs) {
        std::sort(pairs.begin(), pairs.end());
        Csc csc{std::vector<edge_t>(n + 1, 0), {}, std::vector<degree_t>(n, 0)};
        for (const auto& [cited, citing] : pairs) {
            ++csc.offsets[cited + 1];
            csc.sources.push_back(citing);
            ++csc.out_degree[citing];
        }
        for (std::uint64_t p = 0; p < n; ++p) csc.offsets[p + 1] += csc.offsets[p];
        return csc;
    }

    Csc read_csc(const fs::path& dir) {
        return {
            read_array<edge_t>(dir / graph_format::OFFSETS, graph_format::OFFSETS_MAGIC),
            read_array<node_t>(dir / graph_format::SOURCES, graph_format::SOURCES_MAGIC),
            read_array<degree_t>(dir / graph_format::OUT_DEGREE, graph_format::OUT_DEGREE_MAGIC),
        };
    }

    // Distinct pairs with no self-citations, skewed towards low cited ids so
    // some papers are cited far more than others and some buckets stay empty.
    std::vector<Pair> random_pairs(const node_t n, const size_t tries, const unsigned seed) {
        std::mt19937 rng(seed);
        std::set<Pair> pairs;
        for (size_t t = 0; t < tries && n > 1; ++t) {
            const node_t cited = rng() % (rng() % n + 1);
            const node_t citing = rng() % n;
            if (cited != citing) pairs.insert({cited, citing});
        }
        return {pairs.begin(), pairs.end()};
    }

    std::string bucket_name(size_t i) { return std::format("bucket_{:04}.bin", i); }

    // Writes pairs into bucket files under folder, shuffled within each file
    // (extraction appends them in corpus order), and returns a matching input.
    CscBuildInput write_buckets(const fs::path& folder, const std::uint64_t n, const std::uint64_t width,
                                const std::vector<Pair>& pairs, const unsigned seed = 1) {
        fs::create_directories(folder);
        const std::uint64_t buckets = (n - 1) / width + 1;
        std::vector<std::vector<Pair>> grouped(buckets);
        for (const Pair& pair : pairs) grouped[pair.first / width].push_back(pair);

        CscBuildInput input;
        std::mt19937 rng(seed);
        for (size_t b = 0; b < buckets; ++b) {
            std::shuffle(grouped[b].begin(), grouped[b].end(), rng);
            std::vector<node_t> flat;
            for (const auto& [cited, citing] : grouped[b]) {
                flat.push_back(cited);
                flat.push_back(citing);
            }
            input.bucket_files.push_back(folder / bucket_name(b));
            write_bytes(input.bucket_files.back(), flat.data(), flat.size() * sizeof(node_t));
        }

        std::set<node_t> citing;
        for (const Pair& pair : pairs) citing.insert(pair.second);
        input.bucket_width = width;
        input.n = n;
        input.first_raw_id = 1000;
        input.last_raw_id = 1000 + static_cast<std::int64_t>(n) - 1;
        input.counts.files = 3;
        input.counts.papers = n;
        input.counts.papers_with_edges = citing.size();
        input.counts.papers_with_references = std::min<std::uint64_t>(n, citing.size() + 2);
        input.counts.outside = 5;
        input.counts.duplicates = 2;
        input.counts.self_citations = 1;
        input.counts.edges = pairs.size();
        input.counts.references = pairs.size() + 8;
        return input;
    }

    void expect_metadata_matches(const GraphMetadata& meta, const CscBuildInput& input, const Csc& expected) {
        const std::uint64_t n = input.n;
        std::uint64_t dangling = 0, uncited = 0, max_in = 0, max_out = 0;
        for (std::uint64_t p = 0; p < n; ++p) {
            const std::uint64_t in = expected.offsets[p + 1] - expected.offsets[p];
            dangling += expected.out_degree[p] == 0;
            uncited += in == 0;
            max_in = std::max(max_in, in);
            max_out = std::max<std::uint64_t>(max_out, expected.out_degree[p]);
        }
        EXPECT_EQ(meta.n, n);
        EXPECT_EQ(meta.m, expected.sources.size());
        EXPECT_EQ(meta.first_raw_id, input.first_raw_id);
        EXPECT_EQ(meta.last_raw_id, input.last_raw_id);
        EXPECT_EQ(meta.files, input.counts.files);
        EXPECT_EQ(meta.references, input.counts.references);
        EXPECT_EQ(meta.outside, input.counts.outside);
        EXPECT_EQ(meta.duplicates, input.counts.duplicates);
        EXPECT_EQ(meta.self_citations, input.counts.self_citations);
        EXPECT_EQ(meta.papers_with_references, input.counts.papers_with_references);
        EXPECT_EQ(meta.dangling, dangling);
        EXPECT_EQ(meta.uncited, uncited);
        EXPECT_EQ(meta.max_in_degree, max_in);
        EXPECT_EQ(meta.max_out_degree, max_out);
        EXPECT_EQ(meta.became_dangling(), input.counts.papers_with_references - (n - dangling));
    }

    bool any_graph_file_in(const fs::path& dir) {
        for (const char* name : {graph_format::META_BIN, graph_format::META_TXT, graph_format::OFFSETS,
                                 graph_format::SOURCES, graph_format::OUT_DEGREE}) {
            if (fs::exists(dir / name)) return true;
        }
        fs::path tmp = dir / graph_format::META_BIN;
        tmp += ".tmp";
        return fs::exists(tmp);
    }
}

class CscBuilderTest : public testing::Test {
protected:
    void SetUp() override {
        dir = make_temp_dir();
        partial = dir / "graph" / "partial";
        out = dir / "graph";
    }
    void TearDown() override { fs::remove_all(dir); }

    // Builds pairs and checks every file and the metadata against reference_csc.
    void build_and_compare(const std::uint64_t n, const std::uint64_t width, const std::vector<Pair>& pairs) {
        SCOPED_TRACE(std::format("n={} width={} m={}", n, width, pairs.size()));
        const CscBuildInput input = write_buckets(partial, n, width, pairs);
        const GraphMetadata meta = build_csc(input, out);
        const Csc expected = reference_csc(n, pairs);
        const Csc built = read_csc(out);
        EXPECT_EQ(built.offsets, expected.offsets);
        EXPECT_EQ(built.sources, expected.sources);
        EXPECT_EQ(built.out_degree, expected.out_degree);
        expect_metadata_matches(meta, input, expected);
        expect_metadata_matches(graph_format::read_graph_metadata(out / graph_format::META_BIN), input, expected);
        fs::remove_all(partial);
    }

    fs::path dir, partial, out;
};

TEST_F(CscBuilderTest, MatchesAnInMemoryBuildOnRandomGraphs) {
    unsigned seed = 0;
    for (const node_t n : {2u, 7u, 50u, 301u}) {
        for (const std::uint64_t width : {std::uint64_t{1}, std::uint64_t{3}, std::uint64_t{(n + 3) / 4}, std::uint64_t{n},
                                          std::uint64_t{n} + 5}) {
            for (const size_t tries : {size_t{0}, size_t{n}, size_t{n} * 6}) {
                build_and_compare(n, width, random_pairs(n, tries, ++seed));
            }
        }
    }
}

TEST_F(CscBuilderTest, EveryFileHasItsHeaderAndSize) {
    const std::vector<Pair> pairs = random_pairs(40, 200, 7);
    const GraphMetadata meta = build_csc(write_buckets(partial, 40, 6, pairs), out);
    EXPECT_EQ(fs::file_size(out / graph_format::OFFSETS), 16 + 8 * (meta.n + 1));
    EXPECT_EQ(fs::file_size(out / graph_format::SOURCES), 16 + 4 * meta.m);
    EXPECT_EQ(fs::file_size(out / graph_format::OUT_DEGREE), 16 + 4 * meta.n);
    EXPECT_EQ(fs::file_size(out / graph_format::META_BIN), 16 + sizeof(GraphMetadata));
    read_csc(out);  // checks each header
    const std::string text(reinterpret_cast<const char*>(read_bytes(out / graph_format::META_TXT).data()),
                           fs::file_size(out / graph_format::META_TXT));
    EXPECT_NE(text.find(std::format("m={}\n", meta.m)), std::string::npos);
    EXPECT_NE(text.find(std::format("became_dangling={}\n", meta.became_dangling())), std::string::npos);
    fs::path tmp = out / graph_format::META_BIN;
    tmp += ".tmp";
    EXPECT_FALSE(fs::exists(tmp));
}

// One paper cited by every other paper fills one bucket; the rest are empty.
TEST_F(CscBuilderTest, OnePaperCitedByEveryOtherWithEmptyBuckets) {
    std::vector<Pair> pairs;
    for (node_t citing = 1; citing < 500; ++citing) pairs.push_back({0, citing});
    pairs.push_back({499, 3});
    build_and_compare(500, 10, pairs);
}

TEST_F(CscBuilderTest, GraphWithNoEdges) {
    const CscBuildInput input = write_buckets(partial, 9, 4, {});
    const GraphMetadata meta = build_csc(input, out);
    const Csc built = read_csc(out);
    EXPECT_EQ(built.offsets, std::vector<edge_t>(10, 0));
    EXPECT_TRUE(built.sources.empty());
    EXPECT_EQ(built.out_degree, std::vector<degree_t>(9, 0));
    EXPECT_EQ(meta.m, 0u);
    EXPECT_EQ(meta.dangling, 9u);
    EXPECT_EQ(meta.uncited, 9u);
    EXPECT_EQ(meta.max_in_degree, 0u);
    EXPECT_EQ(meta.max_out_degree, 0u);
}

TEST_F(CscBuilderTest, SinglePaper) {
    CscBuildInput input = write_buckets(partial, 1, 1, {});
    input.last_raw_id = input.first_raw_id;
    const GraphMetadata meta = build_csc(input, out);
    EXPECT_EQ(read_csc(out).offsets, (std::vector<edge_t>{0, 0}));
    EXPECT_EQ(meta.n, 1u);
    EXPECT_EQ(meta.dangling, 1u);
}

TEST_F(CscBuilderTest, ACycle) {
    build_and_compare(4, 2, {{1, 0}, {2, 1}, {3, 2}, {0, 3}});
}

// Bucket contents that only a bug in extraction could produce. Each fails the
// build, which removes the graph files it wrote, leaving the bucket files.
class CscBuilderBadBucketTest : public CscBuilderTest {
protected:
    void expect_build_fails(const std::vector<Pair>& pairs, const std::string& message) {
        const CscBuildInput input = write_buckets(partial, 20, 5, pairs);
        try {
            build_csc(input, out);
            FAIL() << "expected the build to fail with: " << message;
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find(message), std::string::npos) << e.what();
        }
        EXPECT_FALSE(any_graph_file_in(out));
        for (const fs::path& path : input.bucket_files) EXPECT_TRUE(fs::exists(path));
    }
};

TEST_F(CscBuilderBadBucketTest, RepeatedPairFails) {
    expect_build_fails({{3, 1}, {12, 4}, {3, 1}}, "(cited 3, citing 1) more than once");
}

TEST_F(CscBuilderBadBucketTest, SelfCitationFails) {
    expect_build_fails({{3, 1}, {12, 12}}, "self-citation (cited 12, citing 12)");
}

TEST_F(CscBuilderBadBucketTest, CitingIdOutOfRangeFails) {
    expect_build_fails({{3, 1}, {12, 20}}, "(cited 12, citing 20), but the graph has 20 papers");
}

TEST_F(CscBuilderBadBucketTest, PairInTheWrongBucketFails) {
    CscBuildInput input = write_buckets(partial, 20, 5, {{3, 1}, {12, 4}});
    // Move bucket 2's pair (cited 12) into bucket 0, whose ids are [0, 5).
    const std::vector<unsigned char> moved = read_bytes(input.bucket_files[2]);
    std::vector<unsigned char> first = read_bytes(input.bucket_files[0]);
    first.insert(first.end(), moved.begin(), moved.end());
    write_bytes(input.bucket_files[0], first.data(), first.size());
    write_bytes(input.bucket_files[2], nullptr, 0);
    try {
        build_csc(input, out);
        FAIL() << "expected the build to fail";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("(cited 12, citing 4), but its cited ids must be in [0, 5)"),
                  std::string::npos) << e.what();
    }
    EXPECT_FALSE(any_graph_file_in(out));
}

TEST_F(CscBuilderTest, PapersWithEdgesMismatchFailsWithoutMetadata) {
    CscBuildInput input = write_buckets(partial, 20, 5, {{3, 1}, {12, 4}, {13, 4}});
    input.counts.papers_with_edges = 3;
    input.counts.papers_with_references = 3;
    try {
        build_csc(input, out);
        FAIL() << "expected the build to fail";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("found 3 papers with edges, but the bucket files have 2"),
                  std::string::npos) << e.what();
    }
    EXPECT_FALSE(any_graph_file_in(out));
}

// A bad input is rejected before anything is deleted: an earlier graph stays,
// byte for byte.
class CscBuilderInputTest : public CscBuilderTest {
protected:
    void SetUp() override {
        CscBuilderTest::SetUp();
        good = write_buckets(partial, 30, 8, random_pairs(30, 120, 3));
        build_csc(good, out);
        before = read_bytes(out / graph_format::META_BIN);
    }

    void expect_rejected(const CscBuildInput& input, const std::string& message) {
        try {
            build_csc(input, out);
            FAIL() << "expected the input to be rejected with: " << message;
        } catch (const std::invalid_argument& e) {
            EXPECT_NE(std::string(e.what()).find(message), std::string::npos) << e.what();
        }
        EXPECT_EQ(read_bytes(out / graph_format::META_BIN), before);
        EXPECT_TRUE(fs::exists(out / graph_format::SOURCES));
    }

    CscBuildInput good;
    std::vector<unsigned char> before;
};

TEST_F(CscBuilderInputTest, MoreThanMaxNodeCountPapers) {
    CscBuildInput input = good;
    input.n = MAX_NODE_COUNT + 1;
    input.counts.papers = input.n;
    input.bucket_width = input.n;
    input.bucket_files.resize(1);
    expect_rejected(input, "stores paper ids as uint32");
}

TEST_F(CscBuilderInputTest, NoPapers) {
    CscBuildInput input = good;
    input.n = 0;
    expect_rejected(input, "n is 0");
}

TEST_F(CscBuilderInputTest, WrongNumberOfBucketFiles) {
    CscBuildInput input = good;
    input.bucket_files.pop_back();
    expect_rejected(input, "need 4 bucket files, but 3 were given");
    input = good;
    input.bucket_width = 0;
    expect_rejected(input, "bucket_width is 0");
}

TEST_F(CscBuilderInputTest, MissingBucketFile) {
    CscBuildInput input = good;
    input.bucket_files[1] = partial / "missing.bin";
    expect_rejected(input, "missing.bin does not exist");
}

TEST_F(CscBuilderInputTest, PartialPair) {
    std::vector<unsigned char> bytes = read_bytes(good.bucket_files[0]);
    bytes.push_back(0);
    write_bytes(good.bucket_files[0], bytes.data(), bytes.size());
    expect_rejected(good, "not a whole number of 8-byte pairs");
}

TEST_F(CscBuilderInputTest, BucketOverTheSizeLimit) {
    CscBuildInput input = good;
    std::uint64_t largest = 0;
    for (const fs::path& path : input.bucket_files) largest = std::max<std::uint64_t>(largest, fs::file_size(path));
    input.max_bucket_bytes = largest - 8;
    expect_rejected(input, "Extract with more buckets");
}

TEST_F(CscBuilderInputTest, RawIdsOutOfOrder) {
    CscBuildInput input = good;
    input.last_raw_id = input.first_raw_id;
    expect_rejected(input, "out of order for 30 papers");
}

TEST_F(CscBuilderInputTest, CountsThatDisagree) {
    CscBuildInput input = good;
    input.counts.papers = 29;
    expect_rejected(input, "read 29 papers, but the graph has 30");
    input = good;
    input.counts.edges += 1;
    input.counts.references += 1;
    expect_rejected(input, "but the bucket files hold");
    input = good;
    input.counts.outside += 1;
    expect_rejected(input, "do not add up");
    input = good;
    input.counts.papers_with_references = input.counts.papers_with_edges - 1;
    expect_rejected(input, "paper counts are inconsistent");
}

// The limit is inclusive: n = MAX_NODE_COUNT is accepted. Validation only, so
// nothing of that size is allocated.
TEST_F(CscBuilderTest, NodeLimitIsInclusive) {
    fs::create_directories(partial);
    CscBuildInput input;
    input.bucket_files = {partial / bucket_name(0)};
    write_bytes(input.bucket_files[0], nullptr, 0);
    input.bucket_width = MAX_NODE_COUNT;
    input.n = MAX_NODE_COUNT;
    input.first_raw_id = 1;
    input.last_raw_id = 2;
    input.counts.papers = input.n;
    EXPECT_NO_THROW(validate_csc_input(input));
    input.n = input.counts.papers = MAX_NODE_COUNT + 1;
    input.bucket_width = input.n;
    EXPECT_THROW(validate_csc_input(input), std::invalid_argument);
}

TEST_F(CscBuilderTest, RebuildReplacesTheGraphAndKeepsOtherFiles) {
    build_csc(write_buckets(partial, 30, 8, random_pairs(30, 150, 11)), out);
    write_bytes(out / "notes.txt", "keep", 4);
    fs::remove_all(partial);
    build_and_compare(12, 5, random_pairs(12, 40, 12));
    EXPECT_TRUE(fs::exists(out / "notes.txt"));
}

TEST(GraphMetadataTest, RoundTrips) {
    const fs::path dir = make_temp_dir();
    GraphMetadata meta;
    std::uint64_t value = 1;
    // Every field distinct, so a swapped pair of fields fails.
    for (std::uint64_t* field : {&meta.n, &meta.m, &meta.files, &meta.references, &meta.outside, &meta.duplicates,
                                 &meta.self_citations, &meta.papers_with_references, &meta.dangling, &meta.uncited,
                                 &meta.max_in_degree, &meta.max_out_degree}) {
        *field = value++ * 1'000'003;
    }
    meta.first_raw_id = -5;
    meta.last_raw_id = 7'165'999'809;
    graph_format::write_graph_metadata(dir, meta);
    const GraphMetadata read = graph_format::read_graph_metadata(dir / graph_format::META_BIN);
    EXPECT_EQ(std::memcmp(&read, &meta, sizeof(meta)), 0);
    fs::remove_all(dir);
}

TEST(GraphMetadataTest, RejectsAnythingButOneRecordOfThisVersion) {
    const fs::path dir = make_temp_dir();
    const fs::path path = dir / graph_format::META_BIN;
    graph_format::write_graph_metadata(dir, GraphMetadata{});
    const std::vector<unsigned char> good = read_bytes(path);

    auto expect_rejected = [&](std::vector<unsigned char> bytes, const std::string& message) {
        write_bytes(path, bytes.data(), bytes.size());
        try {
            graph_format::read_graph_metadata(path);
            ADD_FAILURE() << "expected rejection: " << message;
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find(message), std::string::npos) << e.what();
        }
    };
    std::vector<unsigned char> bytes = good;
    bytes[0] = 'X';
    expect_rejected(bytes, "not a graph metadata file");
    bytes = good;
    bytes[4] = 2;
    expect_rejected(bytes, "has graph format 2");
    bytes = good;
    bytes[8] = 8;
    expect_rejected(bytes, "with 8-byte records");
    bytes = good;
    bytes.pop_back();
    expect_rejected(bytes, "Rebuild the graph");
    bytes = good;
    bytes.push_back(0);
    expect_rejected(bytes, "Rebuild the graph");
    expect_rejected({}, "not a graph metadata file");
    fs::remove(path);
    EXPECT_THROW(graph_format::read_graph_metadata(path), std::runtime_error);
    fs::remove_all(dir);
}
