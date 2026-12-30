#include "test_graph_builder.h"
#include "startorch/graph/graph_format.h"
#include "startorch/graph/graph_verifier.h"
#include "startorch/utils/verify_check.h"

#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace test_graph;
using graph_format::GraphMetadata;

namespace {
    const std::vector<std::string> ALL_CHECKS = {"files", "offsets", "sources", "out-degrees", "report"};

    std::vector<std::string> names_of(const GraphVerifyReport& report) {
        std::vector<std::string> names;
        for (const VerifyCheck& check : report.checks) names.push_back(check.name);
        return names;
    }

    const VerifyCheck& check_named(const GraphVerifyReport& report, const std::string& name) {
        for (const VerifyCheck& check : report.checks) if (check.name == name) return check;
        throw std::runtime_error("no check named " + name);
    }

    // The failure counts, by check name, of every check that failed.
    std::map<std::string, std::uint64_t> failures_of(const GraphVerifyReport& report) {
        std::map<std::string, std::uint64_t> failed;
        for (const VerifyCheck& check : report.checks) if (!check.ok()) failed[check.name] = check.failures;
        return failed;
    }

    template <typename T>
    T peek(const fs::path& path, const size_t index) {
        const std::vector<unsigned char> bytes = read_bytes(path);
        T value;
        std::memcpy(&value, bytes.data() + sizeof(file_format::FileHeader) + index * sizeof(T), sizeof(T));
        return value;
    }

    template <typename T>
    void poke(const fs::path& path, const size_t index, const T value) {
        std::vector<unsigned char> bytes = read_bytes(path);
        std::memcpy(bytes.data() + sizeof(file_format::FileHeader) + index * sizeof(T), &value, sizeof(T));
        write_bytes(path, bytes.data(), bytes.size());
    }
}

// A valid graph, then one copy per check broken on disk.
class GraphVerifierTest : public testing::Test {
protected:
    static constexpr node_t N = 40;

    void SetUp() override {
        dir = make_temp_dir();
        out = dir / "graph";
        pairs = random_pairs(N, 220, 9);
        build_csc(write_buckets(dir / "partial", N, 7, pairs), out);
        csc = reference_csc(N, pairs);
    }
    void TearDown() override { fs::remove_all(dir); }

    // A cited paper other than paper 0 with at least two citing papers. Not
    // paper 0, so changing its start offset is not also a wrong offsets[0].
    node_t cited_twice() const {
        for (node_t p = 1; p < N; ++p) if (csc.offsets[p + 1] - csc.offsets[p] >= 2) return p;
        throw std::runtime_error("no paper is cited twice");
    }

    fs::path dir, out;
    std::vector<Pair> pairs;
    Csc csc;
};

TEST_F(GraphVerifierTest, ValidGraphPasses) {
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_TRUE(report.ok());
    EXPECT_TRUE(report.loaded);
    EXPECT_EQ(names_of(report), ALL_CHECKS);
    EXPECT_EQ(report.metadata.n, N);
    EXPECT_EQ(report.metadata.m, pairs.size());
    EXPECT_EQ(report.dir, out);
}

TEST_F(GraphVerifierTest, GraphWithNoEdgesPasses) {
    fs::remove_all(dir / "partial");
    build_csc(write_buckets(dir / "partial", 6, 4, {}), out);
    EXPECT_TRUE(verify_graph(out).ok());
}

TEST_F(GraphVerifierTest, FileThatDoesNotLoadStopsThere) {
    std::vector<unsigned char> bytes = read_bytes(out / graph_format::SOURCES);
    bytes.resize(bytes.size() - 4);
    write_bytes(out / graph_format::SOURCES, bytes.data(), bytes.size());
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_FALSE(report.ok());
    EXPECT_FALSE(report.loaded);
    EXPECT_EQ(names_of(report), std::vector<std::string>{"files"});
    EXPECT_EQ(report.checks[0].failures, 1u);
    EXPECT_NE(report.checks[0].examples[0].find("sources.bin"), std::string::npos);
}

TEST_F(GraphVerifierTest, MissingFolderIsReportedNotThrown) {
    const GraphVerifyReport report = verify_graph(dir / "nowhere");
    EXPECT_FALSE(report.loaded);
    EXPECT_EQ(failures_of(report), (std::map<std::string, std::uint64_t>{{"files", 1}}));
}

TEST_F(GraphVerifierTest, DecreasingOffsetStopsAfterOffsets) {
    const node_t p = cited_twice();
    poke<edge_t>(out / graph_format::OFFSETS, p, csc.offsets[p + 1] + 1);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(names_of(report), (std::vector<std::string>{"files", "offsets"}));
    EXPECT_EQ(failures_of(report), (std::map<std::string, std::uint64_t>{{"offsets", 1}}));
    EXPECT_NE(check_named(report, "offsets").examples[0].find(std::format("paper {}:", p)), std::string::npos);
}

TEST_F(GraphVerifierTest, WrongEndOffsets) {
    // Raised, not lowered: a lower end would also come before an uncited last paper's start.
    poke<edge_t>(out / graph_format::OFFSETS, N, pairs.size() + 1);
    EXPECT_EQ(failures_of(verify_graph(out)), (std::map<std::string, std::uint64_t>{{"offsets", 1}}));
    poke<edge_t>(out / graph_format::OFFSETS, N, pairs.size());
    ASSERT_GT(csc.offsets[1], 0u) << "paper 0 must be cited, so a start of 1 is not also a decrease";
    poke<edge_t>(out / graph_format::OFFSETS, 0, 1);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(failures_of(report), (std::map<std::string, std::uint64_t>{{"offsets", 1}}));
    EXPECT_NE(check_named(report, "offsets").examples[0].find("offsets[0] is 1"), std::string::npos);
}

// Swapping two citing ids keeps every count, so only the order breaks.
TEST_F(GraphVerifierTest, SourcesOutOfOrder) {
    const node_t p = cited_twice();
    const edge_t e = csc.offsets[p];
    poke<node_t>(out / graph_format::SOURCES, e, csc.sources[e + 1]);
    poke<node_t>(out / graph_format::SOURCES, e + 1, csc.sources[e]);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(failures_of(report), (std::map<std::string, std::uint64_t>{{"sources", 1}}));
    EXPECT_NE(check_named(report, "sources").examples[0].find(std::format("cited paper {}: citing ids are not strictly", p)),
              std::string::npos);
}

TEST_F(GraphVerifierTest, RepeatedSource) {
    const node_t p = cited_twice();
    const edge_t e = csc.offsets[p];
    poke<node_t>(out / graph_format::SOURCES, e + 1, csc.sources[e]);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(check_named(report, "sources").failures, 1u);
    EXPECT_FALSE(check_named(report, "out-degrees").ok()) << "two citing papers' counts changed";
}

TEST_F(GraphVerifierTest, SourceAtOrAboveN) {
    const edge_t last = pairs.size() - 1;
    poke<node_t>(out / graph_format::SOURCES, last, N);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(check_named(report, "sources").failures, 1u);
    EXPECT_NE(check_named(report, "sources").examples[0].find("at or above n = 40"), std::string::npos);
    EXPECT_FALSE(check_named(report, "out-degrees").ok());
}

TEST_F(GraphVerifierTest, SelfCitation) {
    const node_t p = cited_twice();
    poke<node_t>(out / graph_format::SOURCES, csc.offsets[p], p);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(check_named(report, "sources").failures, 1u);
    EXPECT_NE(check_named(report, "sources").examples[0].find("lists itself"), std::string::npos);
}

// One paper's out-degree raised: that paper, and the total. Picked so the
// largest out-degree and the dangling count stay the same.
TEST_F(GraphVerifierTest, WrongOutDegree) {
    const degree_t max_out = *std::max_element(csc.out_degree.begin(), csc.out_degree.end());
    node_t p = 0;
    while (p < N && (csc.out_degree[p] == 0 || csc.out_degree[p] + 1 >= max_out)) ++p;
    ASSERT_LT(p, N);
    poke<degree_t>(out / graph_format::OUT_DEGREE, p, csc.out_degree[p] + 1);
    const GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(failures_of(report), (std::map<std::string, std::uint64_t>{{"out-degrees", 2}}));
}

TEST_F(GraphVerifierTest, MetadataCountsThatDoNotMatch) {
    const GraphMetadata good = graph_format::read_graph_metadata(out / graph_format::META_BIN);
    GraphMetadata meta = good;
    meta.uncited += 1;
    meta.max_out_degree += 1;
    graph_format::write_graph_metadata(out, meta);
    EXPECT_EQ(failures_of(verify_graph(out)), (std::map<std::string, std::uint64_t>{{"report", 2}}));

    meta = good;
    meta.dangling += 1;
    meta.max_in_degree += 1;
    graph_format::write_graph_metadata(out, meta);
    EXPECT_EQ(failures_of(verify_graph(out)), (std::map<std::string, std::uint64_t>{{"report", 2}}));

    meta = good;
    meta.references += 1;
    graph_format::write_graph_metadata(out, meta);
    GraphVerifyReport report = verify_graph(out);
    EXPECT_EQ(failures_of(report), (std::map<std::string, std::uint64_t>{{"report", 1}}));
    EXPECT_NE(check_named(report, "report").examples[0].find("is not the"), std::string::npos);

    meta = good;
    meta.papers_with_references = 0;
    graph_format::write_graph_metadata(out, meta);
    EXPECT_EQ(failures_of(verify_graph(out)), (std::map<std::string, std::uint64_t>{{"report", 1}}));
}

TEST_F(GraphVerifierTest, KeepsOnlyTheFirstExamples) {
    for (node_t p = 0; p < N; ++p) poke<degree_t>(out / graph_format::OUT_DEGREE, p, csc.out_degree[p] + 1);
    const GraphVerifyReport report = verify_graph(out);  // kept: check refers into it
    const VerifyCheck& check = check_named(report, "out-degrees");
    EXPECT_EQ(check.failures, N + 1u);
    EXPECT_EQ(check.examples.size(), VERIFY_MAX_EXAMPLES);
}
