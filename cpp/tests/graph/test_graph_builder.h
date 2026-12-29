#ifndef TEST_GRAPH_BUILDER_H
#define TEST_GRAPH_BUILDER_H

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

/**
 * @brief Helpers for tests that need a small citation graph on disk: bucket
 * files written as extraction writes them, a reference CSC, and file reading.
 * Shared by the CSC builder, graph reader and graph verifier tests.
 */
namespace test_graph {
    namespace fs = std::filesystem;
    using Pair = std::pair<node_t, node_t>;  // (cited, citing)

    inline fs::path make_temp_dir() {
        std::random_device rd;
        for (int i = 0; i < 100; ++i) {
            fs::path dir = fs::temp_directory_path() / ("startorch_graph_test_" + std::to_string(rd()));
            if (fs::create_directory(dir)) return dir;
        }
        throw std::runtime_error("Could not create a temporary directory.");
    }

    inline std::vector<unsigned char> read_bytes(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    inline void write_bytes(const fs::path& path, const void* data, size_t size) {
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
    inline Csc reference_csc(const std::uint64_t n, std::vector<Pair> pairs) {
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

    inline Csc read_csc(const fs::path& dir) {
        return {
            read_array<edge_t>(dir / graph_format::OFFSETS, graph_format::OFFSETS_MAGIC),
            read_array<node_t>(dir / graph_format::SOURCES, graph_format::SOURCES_MAGIC),
            read_array<degree_t>(dir / graph_format::OUT_DEGREE, graph_format::OUT_DEGREE_MAGIC),
        };
    }

    // Distinct pairs with no self-citations, skewed towards low cited ids so
    // some papers are cited far more than others and some buckets stay empty.
    inline std::vector<Pair> random_pairs(const node_t n, const size_t tries, const unsigned seed) {
        std::mt19937 rng(seed);
        std::set<Pair> pairs;
        for (size_t t = 0; t < tries && n > 1; ++t) {
            const node_t cited = rng() % (rng() % n + 1);
            const node_t citing = rng() % n;
            if (cited != citing) pairs.insert({cited, citing});
        }
        return {pairs.begin(), pairs.end()};
    }

    inline std::string bucket_name(size_t i) { return std::format("bucket_{:04}.bin", i); }

    // Writes pairs into bucket files under folder, shuffled within each file
    // (extraction appends them in corpus order), and returns a matching input.
    inline CscBuildInput write_buckets(const fs::path& folder, const std::uint64_t n, const std::uint64_t width,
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
}

#endif
