#include "test_graph_builder.h"
#include "startorch/graph/graph_reader.h"
#include "startorch/graph/pagerank.h"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace test_graph;

namespace {
    // The out-degrees and, per cited paper, its citing papers, from (cited, citing) pairs.
    struct Links {
        std::vector<std::vector<node_t>> citing;
        std::vector<std::uint64_t> out;
    };

    Links links_of(const std::uint64_t n, const std::vector<Pair>& pairs) {
        Links links{std::vector<std::vector<node_t>>(n), std::vector<std::uint64_t>(n, 0)};
        for (const auto& [cited, citing] : pairs) {
            links.citing[cited].push_back(citing);
            ++links.out[citing];
        }
        return links;
    }

    // The exact answer: solve (I - d·S) x = (1 - d)/n · 1 by Gaussian elimination,
    // where S follows citations and sends a dangling paper's score to every
    // paper equally. S is column-stochastic, so x adds up to 1.
    std::vector<double> dense_pagerank(const std::uint64_t n, const std::vector<Pair>& pairs, const double d) {
        const Links links = links_of(n, pairs);
        std::vector<std::vector<long double>> a(n, std::vector<long double>(n + 1, 0.0L));
        for (std::uint64_t p = 0; p < n; ++p) {
            a[p][p] += 1.0L;
            a[p][n] = (1.0L - d) / n;
            for (std::uint64_t u = 0; u < n; ++u) if (links.out[u] == 0) a[p][u] -= static_cast<long double>(d) / n;
            for (const node_t u : links.citing[p]) a[p][u] -= static_cast<long double>(d) / links.out[u];
        }
        for (std::uint64_t col = 0; col < n; ++col) {
            std::uint64_t pivot = col;
            for (std::uint64_t r = col + 1; r < n; ++r) if (std::abs(a[r][col]) > std::abs(a[pivot][col])) pivot = r;
            std::swap(a[col], a[pivot]);
            for (std::uint64_t r = 0; r < n; ++r) {
                if (r == col) continue;
                const long double f = a[r][col] / a[col][col];
                for (std::uint64_t k = col; k <= n; ++k) a[r][k] -= f * a[col][k];
            }
        }
        std::vector<double> x(n);
        for (std::uint64_t p = 0; p < n; ++p) x[p] = static_cast<double>(a[p][n] / a[p][p]);
        return x;
    }

    // An independent method: drop the dangling mass (y = d·M·y + (1 - d)/n),
    // iterate to the floor, then normalize. With a uniform teleport vector this
    // is proportional to PageRank with dangling mass spread uniformly.
    std::vector<double> dropped_dangling_pagerank(const std::uint64_t n, const std::vector<Pair>& pairs, const double d) {
        const Links links = links_of(n, pairs);
        std::vector<double> y(n, 1.0 / n), next(n);
        for (int it = 0; it < 2000; ++it) {
            double change = 0.0;
            for (std::uint64_t p = 0; p < n; ++p) {
                double sum = 0.0;
                for (const node_t u : links.citing[p]) sum += y[u] / links.out[u];
                next[p] = d * sum + (1.0 - d) / n;
                change += std::abs(next[p] - y[p]);
            }
            y.swap(next);
            if (change < 1e-17) break;
        }
        const double total = std::accumulate(y.begin(), y.end(), 0.0);
        for (double& v : y) v /= total;
        return y;
    }

    std::vector<double> full_scores(const PageRankResult& r) {
        std::vector<double> x(r.s);
        for (double& v : x) v += r.alpha;
        return x;
    }

    void expect_close(const std::vector<double>& got, const std::vector<double>& want, const double tolerance) {
        ASSERT_EQ(got.size(), want.size());
        for (size_t p = 0; p < got.size(); ++p) EXPECT_NEAR(got[p], want[p], tolerance) << "paper " << p;
    }

    PageRankParams params_with(const double tolerance = 1e-13, const int threads = 2) {
        PageRankParams params;
        params.tolerance = tolerance;
        params.threads = threads;
        params.max_iterations = 200;
        return params;
    }
}

class PageRankTest : public testing::Test {
protected:
    void SetUp() override { dir = make_temp_dir(); }
    void TearDown() override { fs::remove_all(dir); }

    // Builds pairs into a fresh graph folder and opens it.
    const GraphReader& graph(const std::uint64_t n, const std::vector<Pair>& pairs) {
        const fs::path out = dir / std::format("graph_{}", ++graphs);
        build_csc(write_buckets(dir / std::format("partial_{}", graphs), n, std::max<std::uint64_t>(1, n / 3), pairs), out);
        readers.push_back(std::make_unique<GraphReader>(out));
        return *readers.back();
    }

    fs::path dir;
    int graphs = 0;
    std::vector<std::unique_ptr<GraphReader>> readers;
};

TEST_F(PageRankTest, MatchesTheExactSolutionAndAnIndependentMethod) {
    unsigned seed = 0;
    for (const node_t n : {2u, 5u, 17u, 60u}) {
        for (const size_t tries : {size_t{n}, size_t{n} * 4}) {
            const std::vector<Pair> pairs = random_pairs(n, tries, ++seed);
            SCOPED_TRACE(std::format("n={} m={}", n, pairs.size()));
            const PageRankResult r = compute_pagerank(graph(n, pairs), params_with());
            const std::vector<double> x = full_scores(r);
            expect_close(x, dense_pagerank(n, pairs, 0.5), 1e-12);
            expect_close(x, dropped_dangling_pagerank(n, pairs, 0.5), 1e-12);
            EXPECT_LE(r.final_change, 1e-13);
        }
    }
}

TEST_F(PageRankTest, MatchesTheExactSolutionAtOtherFollowProbabilities) {
    const std::vector<Pair> pairs = random_pairs(40, 160, 77);
    for (const double d : {0.15, 0.85}) {
        PageRankParams params = params_with();
        params.follow_prob = d;
        const PageRankResult r = compute_pagerank(graph(40, pairs), params);
        expect_close(full_scores(r), dense_pagerank(40, pairs, d), 1e-11);
    }
}

TEST_F(PageRankTest, TotalIsOneAndChangeContractsEveryIteration) {
    const PageRankResult r = compute_pagerank(graph(300, random_pairs(300, 1500, 3)), params_with(1e-10, 3));
    ASSERT_GT(r.iterations, 5);
    for (size_t i = 0; i < r.history.size(); ++i) {
        const IterationStats& it = r.history[i];
        EXPECT_LE(std::abs(it.mass_error), 1e-12) << "iteration " << it.iteration;
        // The run's own rule; the ratio itself drifts above 0.5 once the change is tiny.
        if (i > 0) EXPECT_FALSE(contraction_problem(r.history[i - 1].l1_change, it.l1_change, 0.5)) << "iteration " << it.iteration;
        if (i > 0 && r.history[i - 1].l1_change > 1e-6) EXPECT_LE(it.ratio, 0.5 + 1e-9) << "iteration " << it.iteration;
    }
    double total = 300 * r.alpha;
    for (const double v : r.s) total += v;
    EXPECT_NEAR(total, 1.0, 1e-12);
    EXPECT_TRUE(std::isnan(r.history[0].ratio));
}

TEST_F(PageRankTest, DefaultSettingsConvergeWithinThirtyFiveIterations) {
    PageRankParams params;  // follow_prob 0.5, tolerance 1e-10, cap 50
    params.threads = 2;
    const PageRankResult r = compute_pagerank(graph(500, random_pairs(500, 4000, 21)), params);
    EXPECT_LE(r.iterations, 35);
    EXPECT_LE(r.final_change, 1e-10);
}

// Every iteration's numbers, against a plain power iteration on the full score
// x: x' = d·(M·x + δ/n) + (1 - d)/n, where δ is the dangling papers' score.
TEST_F(PageRankTest, EachIterationMatchesAPlainPowerIteration) {
    const std::uint64_t n = 50;
    const std::vector<Pair> pairs = random_pairs(n, 150, 13);
    const Links links = links_of(n, pairs);
    const double d = 0.5;
    const PageRankResult r = compute_pagerank(graph(n, pairs), params_with(1e-10));
    std::vector<double> x(n, 1.0 / n), next(n);
    for (const IterationStats& it : r.history) {
        double dangling = 0.0;
        for (std::uint64_t u = 0; u < n; ++u) if (links.out[u] == 0) dangling += x[u];
        double change = 0.0;
        for (std::uint64_t p = 0; p < n; ++p) {
            double sum = 0.0;
            for (const node_t u : links.citing[p]) sum += x[u] / links.out[u];
            next[p] = d * (sum + dangling / n) + (1 - d) / n;
            change += std::abs(next[p] - x[p]);
        }
        x.swap(next);
        EXPECT_NEAR(it.dangling_mass, dangling, 1e-14) << "iteration " << it.iteration;
        EXPECT_NEAR(it.alpha, (1 - d + d * dangling) / n, 1e-16) << "iteration " << it.iteration;
        EXPECT_NEAR(it.l1_change, change, 1e-14) << "iteration " << it.iteration;
        EXPECT_NEAR(it.max_score, n * *std::max_element(x.begin(), x.end()), 1e-12) << "iteration " << it.iteration;
    }
    expect_close(full_scores(r), x, 1e-15);
}

TEST_F(PageRankTest, AllPapersDangling) {
    const PageRankResult r = compute_pagerank(graph(7, {}), params_with());
    EXPECT_EQ(r.iterations, 1);
    EXPECT_EQ(r.final_change, 0.0);
    EXPECT_DOUBLE_EQ(r.alpha, 1.0 / 7);
    for (const double v : r.s) EXPECT_EQ(v, 0.0);
}

TEST_F(PageRankTest, ACycleHasNoDanglingPapersAndStaysUniform) {
    const PageRankResult r = compute_pagerank(graph(4, {{1, 0}, {2, 1}, {3, 2}, {0, 3}}), params_with());
    EXPECT_EQ(r.history[0].dangling_mass, 0.0);
    expect_close(full_scores(r), std::vector<double>(4, 0.25), 1e-15);
}

TEST_F(PageRankTest, AStarRanksItsHubFirst) {
    std::vector<Pair> pairs;
    for (node_t u = 1; u < 10; ++u) pairs.push_back({0, u});
    const PageRankResult r = compute_pagerank(graph(12, pairs), params_with());  // papers 10, 11 isolated
    const std::vector<double> x = full_scores(r);
    expect_close(x, dense_pagerank(12, pairs, 0.5), 1e-12);
    EXPECT_GT(x[0], x[1]);
    EXPECT_EQ(r.s[10], 0.0);
    EXPECT_EQ(r.s[1], 0.0) << "an uncited paper gets only alpha";
    EXPECT_EQ(x[10], x[11]);
}

TEST_F(PageRankTest, OnePaper) {
    const PageRankResult r = compute_pagerank(graph(1, {}), params_with());
    EXPECT_EQ(r.alpha, 1.0);
    EXPECT_EQ(r.s, std::vector<double>{0.0});
}

TEST_F(PageRankTest, SameBitsForAnyThreadCount) {
    const GraphReader& g = graph(20000, random_pairs(20000, 60000, 8));
    // First, that this graph is sensitive to summation order: different chunk
    // counts give different bits. Otherwise the comparison below proves nothing.
    {
        PageRankParams params = params_with(1e-10, 1);
        params.chunks = 7;
        const PageRankResult seven = compute_pagerank(g, params);
        params.chunks = 4096;
        const PageRankResult many = compute_pagerank(g, params);
        ASSERT_NE(std::memcmp(seven.s.data(), many.s.data(), many.s.size() * sizeof(double)), 0)
            << "pick a graph whose sums round differently in different orders";
    }
    for (const std::uint64_t chunks : {std::uint64_t{64}, std::uint64_t{4096}}) {
        PageRankParams params = params_with(1e-10, 1);
        params.chunks = chunks;
        const PageRankResult one = compute_pagerank(g, params);
        for (const int threads : {2, 7}) {
            params.threads = threads;
            const PageRankResult many = compute_pagerank(g, params);
            EXPECT_EQ(many.iterations, one.iterations);
            EXPECT_EQ(std::memcmp(&many.alpha, &one.alpha, sizeof(double)), 0);
            ASSERT_EQ(many.s.size(), one.s.size());
            EXPECT_EQ(std::memcmp(many.s.data(), one.s.data(), one.s.size() * sizeof(double)), 0)
                << threads << " threads, " << chunks << " chunks";
        }
    }
}

TEST_F(PageRankTest, ChunkCountDoesNotChangeTheAnswer) {
    const std::vector<Pair> pairs = random_pairs(60, 300, 4);
    const GraphReader& g = graph(60, pairs);
    const std::vector<double> exact = dense_pagerank(60, pairs, 0.5);
    for (const std::uint64_t chunks : {std::uint64_t{1}, std::uint64_t{3}, std::uint64_t{59}, std::uint64_t{4096}}) {
        PageRankParams params = params_with();
        params.chunks = chunks;
        expect_close(full_scores(compute_pagerank(g, params)), exact, 1e-12);
    }
}

TEST_F(PageRankTest, IterationCapFails) {
    PageRankParams params = params_with(1e-10);
    params.max_iterations = 2;
    const fs::path csv = dir / "pagerank" / "iterations.csv";
    try {
        compute_pagerank(graph(300, random_pairs(300, 1500, 3)), params, csv);
        FAIL() << "expected the run to fail";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("did not converge in 2 iterations"), std::string::npos) << e.what();
    }
    std::ifstream in(csv);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    EXPECT_EQ(lines.size(), 3u) << "the header and both iterations stay";
}

TEST_F(PageRankTest, CsvHasOneRowPerIteration) {
    const fs::path csv = dir / "pagerank" / "iterations.csv";
    const PageRankResult r = compute_pagerank(graph(100, random_pairs(100, 400, 6)), params_with(1e-10), csv);
    std::ifstream in(csv);
    std::string header;
    std::getline(in, header);
    EXPECT_EQ(header, ITERATIONS_CSV_HEADER);
    int rows = 0;
    for (std::string line; std::getline(in, line); ++rows) {
        std::vector<std::string> fields;
        std::stringstream fields_in(line);
        for (std::string field; std::getline(fields_in, field, ',');) fields.push_back(field);
        if (line.back() == ',') fields.push_back("");
        ASSERT_EQ(fields.size(), 10u) << line;
        const IterationStats& it = r.history[rows];
        EXPECT_EQ(std::stoi(fields[0]), it.iteration);
        EXPECT_EQ(std::stod(fields[1]), it.l1_change) << "written in full precision";
        EXPECT_EQ(fields[2].empty(), rows == 0) << "only the first iteration has no ratio";
        EXPECT_EQ(std::stod(fields[3]), it.alpha);
    }
    EXPECT_EQ(rows, r.iterations);
}

TEST_F(PageRankTest, CorruptGraphFailsBeforeIterating) {
    const std::vector<Pair> pairs = random_pairs(30, 100, 2);
    const GraphReader& good = graph(30, pairs);
    const fs::path sources = good.dir() / graph_format::SOURCES;
    std::vector<unsigned char> bytes = read_bytes(sources);
    const node_t n = 30;
    std::memcpy(bytes.data() + sizeof(file_format::FileHeader), &n, sizeof(n));
    write_bytes(sources, bytes.data(), bytes.size());
    const GraphReader broken(good.dir());
    try {
        compute_pagerank(broken, params_with());
        FAIL() << "expected the run to fail";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("1 source ids at or above n = 30"), std::string::npos) << e.what();
    }
}

TEST_F(PageRankTest, CorruptOffsetsFailBeforeIterating) {
    const GraphReader& good = graph(30, random_pairs(30, 100, 2));
    const fs::path offsets = good.dir() / graph_format::OFFSETS;
    std::vector<unsigned char> bytes = read_bytes(offsets);
    const edge_t huge = 1'000'000;
    std::memcpy(bytes.data() + sizeof(file_format::FileHeader) + 5 * sizeof(edge_t), &huge, sizeof(huge));
    write_bytes(offsets, bytes.data(), bytes.size());
    const GraphReader broken(good.dir());
    EXPECT_THROW(compute_pagerank(broken, params_with()), std::runtime_error);
}

TEST_F(PageRankTest, InvalidParameters) {
    const GraphReader& g = graph(5, {{0, 1}});
    auto expect_invalid = [&](auto change) {
        PageRankParams params;
        change(params);
        EXPECT_THROW(compute_pagerank(g, params), std::invalid_argument);
    };
    expect_invalid([](PageRankParams& p) { p.follow_prob = 0.0; });
    expect_invalid([](PageRankParams& p) { p.follow_prob = 1.0; });
    expect_invalid([](PageRankParams& p) { p.follow_prob = std::nan(""); });
    expect_invalid([](PageRankParams& p) { p.tolerance = 0.0; });
    expect_invalid([](PageRankParams& p) { p.max_iterations = 0; });
    expect_invalid([](PageRankParams& p) { p.threads = 0; });
    expect_invalid([](PageRankParams& p) { p.chunks = 0; });
}

// The run checks on values a correct run never produces.
TEST(PageRankChecksTest, MassProblem) {
    EXPECT_FALSE(mass_problem(0.0));
    EXPECT_FALSE(mass_problem(-MASS_TOLERANCE));
    EXPECT_TRUE(mass_problem(2e-9));
    EXPECT_TRUE(mass_problem(-0.18));  // dangling mass left out of δ
    EXPECT_TRUE(mass_problem(std::nan("")));
}

TEST(PageRankChecksTest, ContractionProblem) {
    EXPECT_FALSE(contraction_problem(1e-3, 5e-4, 0.5));
    EXPECT_FALSE(contraction_problem(1e-3, 5e-4 * (1 + 1e-10), 0.5)) << "rounding is allowed";
    EXPECT_TRUE(contraction_problem(1e-3, 6e-4, 0.5));
    EXPECT_TRUE(contraction_problem(1e-3, 1e-3, 0.85 - 0.1));
    EXPECT_FALSE(contraction_problem(1e-13, 1e-12, 0.5)) << "below the floor, rounding dominates";
    EXPECT_TRUE(contraction_problem(1e-3, std::numeric_limits<double>::infinity(), 0.5));
    const auto message = contraction_problem(1e-3, 9e-4, 0.5);
    ASSERT_TRUE(message);
    EXPECT_NE(message->find("a ratio of 0.9, above follow_prob = 0.5"), std::string::npos) << *message;
}
