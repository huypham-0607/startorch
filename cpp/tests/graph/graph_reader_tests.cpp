#include "test_graph_builder.h"
#include "startorch/graph/graph_format.h"
#include "startorch/graph/graph_reader.h"

#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <vector>

using namespace test_graph;
using graph_format::GraphMetadata;

class GraphReaderTest : public testing::Test {
protected:
    void SetUp() override {
        dir = make_temp_dir();
        out = dir / "graph";
        pairs = random_pairs(40, 200, 5);
        build_csc(write_buckets(dir / "partial", 40, 7, pairs), out);
    }
    void TearDown() override { fs::remove_all(dir); }

    void expect_load_fails(const std::string& message) {
        try {
            GraphReader reader(out);
            FAIL() << "expected the load to fail with: " << message;
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find(message), std::string::npos) << e.what();
        }
    }

    // Overwrites bytes [offset, offset + size) of a file in place.
    void overwrite(const fs::path& path, const size_t offset, const void* data, const size_t size) {
        std::vector<unsigned char> bytes = read_bytes(path);
        ASSERT_LE(offset + size, bytes.size());
        std::memcpy(bytes.data() + offset, data, size);
        write_bytes(path, bytes.data(), bytes.size());
    }

    fs::path dir, out;
    std::vector<Pair> pairs;
};

TEST_F(GraphReaderTest, MapsTheArraysTheBuildWrote) {
    const GraphReader reader(out);
    const Csc expected = reference_csc(40, pairs);
    EXPECT_EQ(std::vector<edge_t>(reader.offsets().begin(), reader.offsets().end()), expected.offsets);
    EXPECT_EQ(std::vector<node_t>(reader.sources().begin(), reader.sources().end()), expected.sources);
    EXPECT_EQ(std::vector<degree_t>(reader.out_degree().begin(), reader.out_degree().end()), expected.out_degree);
    EXPECT_EQ(reader.metadata().n, 40u);
    EXPECT_EQ(reader.metadata().m, pairs.size());
    EXPECT_EQ(reader.dir(), out);
}

TEST_F(GraphReaderTest, LoadsAGraphWithNoEdges) {
    fs::remove_all(dir / "partial");
    build_csc(write_buckets(dir / "partial", 5, 2, {}), out);
    const GraphReader reader(out);
    EXPECT_TRUE(reader.sources().empty());
    EXPECT_EQ(reader.offsets().size(), 6u);
}

TEST_F(GraphReaderTest, MissingMetadata) {
    fs::remove(out / graph_format::META_BIN);
    expect_load_fails("Run build-graph");
}

TEST_F(GraphReaderTest, MissingDataFile) {
    for (const char* name : {graph_format::OFFSETS, graph_format::SOURCES, graph_format::OUT_DEGREE}) {
        SCOPED_TRACE(name);
        const std::vector<unsigned char> saved = read_bytes(out / name);
        fs::remove(out / name);
        expect_load_fails(std::string(name) + " is missing");
        write_bytes(out / name, saved.data(), saved.size());
    }
}

TEST_F(GraphReaderTest, WrongMagic) {
    overwrite(out / graph_format::SOURCES, 0, "STGD", 4);
    expect_load_fails("does not start with the magic number STGS");
}

TEST_F(GraphReaderTest, WrongVersion) {
    const std::uint32_t version = graph_format::VERSION + 1;
    overwrite(out / graph_format::OUT_DEGREE, 4, &version, 4);
    expect_load_fails("has graph format 2");
}

TEST_F(GraphReaderTest, WrongElementSizeOrReserved) {
    const std::uint32_t eight = 8, one = 1;
    overwrite(out / graph_format::SOURCES, 8, &eight, 4);
    expect_load_fails("stores 8-byte elements");
    overwrite(out / graph_format::SOURCES, 8, "\x04\0\0\0", 4);
    overwrite(out / graph_format::SOURCES, 12, &one, 4);
    expect_load_fails("reserved field 1");
}

TEST_F(GraphReaderTest, WrongElementCount) {
    std::vector<unsigned char> bytes = read_bytes(out / graph_format::OFFSETS);
    bytes.resize(bytes.size() - 8);
    write_bytes(out / graph_format::OFFSETS, bytes.data(), bytes.size());
    expect_load_fails("need 41 elements");

    bytes = read_bytes(out / graph_format::SOURCES);
    bytes.push_back(0);
    write_bytes(out / graph_format::SOURCES, bytes.data(), bytes.size());
    expect_load_fails("offsets.bin holds");  // offsets.bin is checked first and is still short
}

TEST_F(GraphReaderTest, ShorterThanAHeader) {
    write_bytes(out / graph_format::OUT_DEGREE, "STG", 3);
    expect_load_fails("too short to hold its header");
}

TEST_F(GraphReaderTest, MetadataWithNoPapers) {
    GraphMetadata meta = graph_format::read_graph_metadata(out / graph_format::META_BIN);
    meta.n = 0;
    graph_format::write_graph_metadata(out, meta);
    expect_load_fails("a graph holds 1 to");
}
