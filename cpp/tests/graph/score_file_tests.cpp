#include "test_graph_builder.h"
#include "startorch/graph/graph_reader.h"
#include "startorch/graph/score_file.h"
#include "startorch/graph/score_format.h"
#include "startorch/graph/score_verifier.h"
#include "startorch/utils/file_header.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace test_graph;
using score_format::PageRankMetadata;

namespace {
    // κ by sorting a copy, the obvious way.
    ScoreSummary sorted_summary(const std::vector<float>& a) {
        ScoreSummary s;
        std::vector<float> positive;
        for (const float x : a) {
            if (std::isfinite(x)) s.total += x;
            if (x > 0.0f && std::isfinite(x)) positive.push_back(x);
        }
        std::sort(positive.begin(), positive.end());
        s.nonzero = positive.size();
        if (!positive.empty()) {
            s.max_score = positive.back();
            s.kappa = positive[(positive.size() - 1) / 2];
        }
        return s;
    }

    void expect_same(const ScoreSummary& got, const ScoreSummary& want) {
        EXPECT_EQ(got.nonzero, want.nonzero);
        EXPECT_EQ(got.max_score, want.max_score);
        EXPECT_EQ(got.kappa, want.kappa);
        EXPECT_DOUBLE_EQ(got.total, want.total);
    }

    PageRankParams test_params() {
        PageRankParams params;
        params.threads = 2;
        return params;
    }

    // Rewrites one byte range of a file in place.
    void overwrite(const fs::path& path, const size_t offset, const void* data, const size_t size) {
        std::vector<unsigned char> bytes = read_bytes(path);
        ASSERT_LE(offset + size, bytes.size());
        std::memcpy(bytes.data() + offset, data, size);
        write_bytes(path, bytes.data(), bytes.size());
    }

    constexpr size_t HEADER = sizeof(file_format::FileHeader);
}

// --- summarize_scores ----------------------------------------------------------

TEST(SummarizeScoresTest, MatchesASortedCopy) {
    std::mt19937 rng(5);
    for (const size_t n : {1u, 2u, 3u, 10u, 1001u, 50000u}) {
        for (int trial = 0; trial < 4; ++trial) {
            std::vector<float> a(n);
            std::uniform_real_distribution<float> wide(-30.0f, 30.0f);
            std::uniform_int_distribution<int> few(0, 5);
            for (float& x : a) {
                switch (trial) {
                    case 0: x = std::exp(wide(rng)); break;                       // spread over many exponents
                    case 1: x = static_cast<float>(few(rng)); break;               // many repeats, many zeros
                    case 2: x = 1.0f + static_cast<float>(few(rng)) * 1e-7f; break;  // differ only in the low bits
                    default: x = few(rng) == 0 ? 0.0f : std::exp(wide(rng)) * 1e-3f;
                }
            }
            SCOPED_TRACE(std::format("n={} trial={}", n, trial));
            expect_same(summarize_scores(a), sorted_summary(a));
        }
    }
}

TEST(SummarizeScoresTest, EvenAndOddCountsTakeTheLowerMedian) {
    EXPECT_EQ(summarize_scores(std::vector<float>{3, 1, 2}).kappa, 2.0);
    EXPECT_EQ(summarize_scores(std::vector<float>{4, 1, 3, 2}).kappa, 2.0);
    EXPECT_EQ(summarize_scores(std::vector<float>{0, 0, 0, 7}).kappa, 7.0) << "zeros are not counted";
    EXPECT_EQ(summarize_scores(std::vector<float>{5}).kappa, 5.0);
}

TEST(SummarizeScoresTest, NoPositiveValues) {
    const ScoreSummary s = summarize_scores(std::vector<float>{0, 0, 0});
    EXPECT_EQ(s.nonzero, 0u);
    EXPECT_EQ(s.kappa, 0.0);
    EXPECT_EQ(s.max_score, 0.0);
    EXPECT_EQ(s.total, 0.0);
    EXPECT_EQ(summarize_scores(std::vector<float>{}).nonzero, 0u);
}

TEST(SummarizeScoresTest, BadValuesAreLeftOut) {
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    const std::vector<float> a{nan, 2.0f, -1.0f, inf, 1.0f, -inf, std::numeric_limits<float>::denorm_min()};
    const ScoreSummary s = summarize_scores(a);
    EXPECT_EQ(s.nonzero, 3u);
    EXPECT_EQ(s.max_score, 2.0);
    EXPECT_EQ(s.kappa, 1.0);
    EXPECT_DOUBLE_EQ(s.total, 2.0 + 1.0 - 1.0 + std::numeric_limits<float>::denorm_min());
}

// --- metadata ------------------------------------------------------------------

class ScoreFileTest : public testing::Test {
protected:
    void SetUp() override { dir = make_temp_dir(); }
    void TearDown() override { fs::remove_all(dir); }

    // Builds pairs into a graph folder and returns it.
    fs::path graph(const std::uint64_t n, const std::vector<Pair>& pairs) {
        const fs::path out = dir / std::format("graph_{}", ++graphs);
        build_csc(write_buckets(dir / std::format("partial_{}", graphs), n, std::max<std::uint64_t>(1, n / 3), pairs), out);
        return out;
    }

    // A graph with its scores computed into the returned folder.
    fs::path scored(const std::uint64_t n = 40, const unsigned seed = 3) {
        const fs::path g = graph(n, random_pairs(static_cast<node_t>(n), n * 3, seed));
        const fs::path out = dir / std::format("pagerank_{}", graphs);
        compute_scores(g, out, test_params());
        return out;
    }

    PageRankMetadata valid_metadata() {
        PageRankMetadata meta;
        meta.n = 10;
        meta.m = 20;
        meta.first_raw_id = 7;
        meta.last_raw_id = 99;
        meta.follow_prob = 0.5;
        meta.tolerance = 1e-10;
        meta.max_iterations = 50;
        meta.iterations = 30;
        meta.final_change = 5e-11;
        meta.n_alpha = 0.7;
        meta.kappa = 0.25;
        meta.nonzero = 6;
        meta.max_score = 4.5;
        return meta;
    }

    fs::path dir;
    int graphs = 0;
};

TEST_F(ScoreFileTest, MetadataRoundTrip) {
    const PageRankMetadata meta = valid_metadata();
    score_format::write_pagerank_metadata(dir, meta);
    const PageRankMetadata back = score_format::read_pagerank_metadata(dir / score_format::META_BIN);
    EXPECT_EQ(std::memcmp(&back, &meta, sizeof(meta)), 0);
    EXPECT_FALSE(fs::exists(dir / (std::string(score_format::META_BIN) + score_format::TMP_SUFFIX)));
    std::ifstream txt(dir / score_format::META_TXT);
    const std::string text((std::istreambuf_iterator<char>(txt)), {});
    EXPECT_NE(text.find("kappa=0.25\n"), std::string::npos);
    EXPECT_NE(text.find("n_alpha=0.7\n"), std::string::npos);
}

TEST_F(ScoreFileTest, MetadataReadRejectsOtherFiles) {
    const fs::path path = dir / score_format::META_BIN;
    EXPECT_THROW(score_format::read_pagerank_metadata(path), std::runtime_error) << "missing";
    score_format::write_pagerank_metadata(dir, valid_metadata());
    const std::vector<unsigned char> good = read_bytes(path);

    overwrite(path, 0, "STGM", 4);
    EXPECT_THROW(score_format::read_pagerank_metadata(path), std::runtime_error) << "another magic";
    write_bytes(path, good.data(), good.size());
    const std::uint32_t version = 2;
    overwrite(path, 4, &version, sizeof(version));
    EXPECT_THROW(score_format::read_pagerank_metadata(path), std::runtime_error) << "another version";
    write_bytes(path, good.data(), good.size() - 1);
    EXPECT_THROW(score_format::read_pagerank_metadata(path), std::runtime_error) << "truncated";
}

TEST_F(ScoreFileTest, MetadataProblems) {
    EXPECT_FALSE(score_format::metadata_problem(valid_metadata()));
    auto problem = [&](auto change) {
        PageRankMetadata meta = valid_metadata();
        change(meta);
        return score_format::metadata_problem(meta).has_value();
    };
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.n = 0; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.n = MAX_NODE_COUNT + 1; }));
    EXPECT_FALSE(problem([](PageRankMetadata& m) { m.n = MAX_NODE_COUNT; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.iterations = 0; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.iterations = 51; }));
    EXPECT_FALSE(problem([](PageRankMetadata& m) { m.iterations = 50; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.final_change = 2e-10; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.final_change = std::numeric_limits<double>::quiet_NaN(); }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.n_alpha = 0.4; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.n_alpha = 1.1; }));
    EXPECT_FALSE(problem([](PageRankMetadata& m) { m.n_alpha = 1.0; }));
    EXPECT_FALSE(problem([](PageRankMetadata& m) { m.n_alpha = 0.5; }));
    EXPECT_TRUE(problem([](PageRankMetadata& m) { m.follow_prob = 1.0; }));
}

// --- write_scores, compute_scores, ScoreReader -----------------------------------

TEST_F(ScoreFileTest, SavesFloatScoresAndTheirMetadata) {
    const std::uint64_t n = 60;
    const fs::path g = graph(n, random_pairs(n, 200, 11));
    const GraphReader reader(g);
    const PageRankResult r = compute_pagerank(reader, test_params());
    const fs::path out = dir / "pagerank";
    const PageRankMetadata meta = write_scores(out, reader.metadata(), test_params(), r);

    const ScoreReader scores(out);
    ASSERT_EQ(scores.scores().size(), n);
    std::vector<float> want(n);
    for (std::uint64_t p = 0; p < n; ++p) {
        want[p] = static_cast<float>(static_cast<double>(n) * r.s[p]);
        EXPECT_EQ(scores.scores()[p], want[p]) << "paper " << p;
    }
    const PageRankMetadata& stored = scores.metadata();
    EXPECT_EQ(std::memcmp(&stored, &meta, sizeof(meta)), 0);
    EXPECT_EQ(stored.n, n);
    EXPECT_EQ(stored.m, reader.metadata().m);
    EXPECT_EQ(stored.first_raw_id, reader.metadata().first_raw_id);
    EXPECT_EQ(stored.last_raw_id, reader.metadata().last_raw_id);
    EXPECT_EQ(stored.follow_prob, 0.5);
    EXPECT_EQ(stored.tolerance, 1e-10);
    EXPECT_EQ(stored.max_iterations, 50u);
    EXPECT_EQ(stored.iterations, static_cast<std::uint64_t>(r.iterations));
    EXPECT_EQ(stored.final_change, r.final_change);
    EXPECT_EQ(stored.n_alpha, static_cast<double>(n) * r.alpha);
    const ScoreSummary summary = sorted_summary(want);
    EXPECT_EQ(stored.kappa, summary.kappa);
    EXPECT_EQ(stored.nonzero, summary.nonzero);
    EXPECT_EQ(stored.max_score, summary.max_score);
    EXPECT_EQ(stored.nonzero, n - reader.metadata().uncited) << "exactly the cited papers have a > 0";
    EXPECT_NEAR(summary.total / n + stored.n_alpha, 1.0, 1e-6);
    EXPECT_FALSE(fs::exists(out / (std::string(score_format::SCORES) + score_format::TMP_SUFFIX)));
}

TEST_F(ScoreFileTest, ComputeScoresWritesEveryFile) {
    const fs::path out = scored();
    for (const char* name : {score_format::SCORES, score_format::META_BIN, score_format::META_TXT, score_format::ITERATIONS}) {
        EXPECT_TRUE(fs::is_regular_file(out / name)) << name;
    }
    const ScoreReader scores(out);
    std::ifstream csv(out / score_format::ITERATIONS);
    std::string line;
    size_t rows = 0;
    while (std::getline(csv, line)) ++rows;
    EXPECT_EQ(rows, 1 + scores.metadata().iterations) << "a header, then one row per iteration";
}

TEST_F(ScoreFileTest, NoEdgesGivesZeroScoresAndZeroKappa) {
    const fs::path out = dir / "pagerank";
    compute_scores(graph(5, {}), out, test_params());
    const ScoreReader scores(out);
    for (const float a : scores.scores()) EXPECT_EQ(a, 0.0f);
    EXPECT_EQ(scores.metadata().nonzero, 0u);
    EXPECT_EQ(scores.metadata().kappa, 0.0);
    EXPECT_DOUBLE_EQ(scores.metadata().n_alpha, 1.0) << "every paper is dangling, so all the score is alpha";
}

TEST_F(ScoreFileTest, AFailedRunWritesNoScores) {
    const fs::path g = graph(40, random_pairs(40, 120, 2));
    const fs::path out = dir / "pagerank";
    PageRankParams params = test_params();
    params.max_iterations = 3;
    EXPECT_THROW(compute_scores(g, out, params), std::runtime_error);
    EXPECT_FALSE(fs::exists(out / score_format::SCORES));
    EXPECT_FALSE(fs::exists(out / score_format::META_BIN));
    EXPECT_TRUE(fs::exists(out / score_format::ITERATIONS)) << "the log of the failed run stays";
}

TEST_F(ScoreFileTest, WriteScoresRejectsAResultThatDoesNotFit) {
    const fs::path g = graph(10, random_pairs(10, 30, 4));
    const GraphReader reader(g);
    PageRankResult r = compute_pagerank(reader, test_params());
    const fs::path out = dir / "pagerank";

    PageRankResult shorter = r;
    shorter.s.pop_back();
    EXPECT_THROW(write_scores(out, reader.metadata(), test_params(), shorter), std::invalid_argument);
    PageRankResult unconverged = r;
    unconverged.final_change = 1e-9;
    EXPECT_THROW(write_scores(out, reader.metadata(), test_params(), unconverged), std::invalid_argument);
    PageRankResult over_cap = r;
    over_cap.iterations = 51;
    EXPECT_THROW(write_scores(out, reader.metadata(), test_params(), over_cap), std::invalid_argument);
    EXPECT_FALSE(fs::exists(out / score_format::SCORES));
}

TEST_F(ScoreFileTest, AnInterruptedWriteLeavesNoMetadata) {
    const fs::path g = graph(10, random_pairs(10, 30, 4));
    const GraphReader reader(g);
    const PageRankResult r = compute_pagerank(reader, test_params());
    const fs::path out = dir / "pagerank";
    write_scores(out, reader.metadata(), test_params(), r);
    ASSERT_TRUE(fs::exists(out / score_format::META_BIN));

    // A directory where the temporary score file goes makes the next write fail midway.
    fs::create_directory(out / (std::string(score_format::SCORES) + score_format::TMP_SUFFIX));
    EXPECT_ANY_THROW(write_scores(out, reader.metadata(), test_params(), r));
    EXPECT_FALSE(fs::exists(out / score_format::META_BIN)) << "the old metadata goes first";
    EXPECT_THROW(ScoreReader{out}, std::runtime_error);
}

TEST_F(ScoreFileTest, ReaderRejectsBrokenFiles) {
    const fs::path out = scored();
    const fs::path scores = out / score_format::SCORES, meta = out / score_format::META_BIN;
    const std::vector<unsigned char> good_scores = read_bytes(scores), good_meta = read_bytes(meta);
    auto restore = [&]() {
        write_bytes(scores, good_scores.data(), good_scores.size());
        write_bytes(meta, good_meta.data(), good_meta.size());
    };
    EXPECT_NO_THROW(ScoreReader{out});

    write_bytes(scores, good_scores.data(), good_scores.size() - 4);
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "one score short";
    std::vector<unsigned char> longer = good_scores;
    longer.insert(longer.end(), 4, 0);
    write_bytes(scores, longer.data(), longer.size());
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "one score too many";
    restore();
    overwrite(scores, 0, "STGO", 4);
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "another magic";
    restore();
    const std::uint32_t eight = 8;
    overwrite(scores, 8, &eight, sizeof(eight));
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "another element size";
    restore();
    const std::uint32_t one = 1;
    overwrite(scores, 12, &one, sizeof(one));
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "reserved not 0";
    restore();
    const double above_tolerance = 1.0;
    overwrite(meta, HEADER + offsetof(PageRankMetadata, final_change), &above_tolerance, sizeof(double));
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "a run that did not converge";
    restore();
    fs::remove(scores);
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "no score file";
    restore();
    fs::remove(meta);
    EXPECT_THROW(ScoreReader{out}, std::runtime_error) << "no metadata";
}

// --- verify_pagerank -------------------------------------------------------------

class ScoreVerifierTest : public ScoreFileTest {
protected:
    // The failures per check, by name; -1 for a check that did not run.
    static std::map<std::string, std::int64_t> failures(const ScoreVerifyReport& report) {
        std::map<std::string, std::int64_t> result{{"files", -1}, {"values", -1}, {"total", -1}, {"report", -1}};
        for (const VerifyCheck& check : report.checks) result[check.name] = static_cast<std::int64_t>(check.failures);
        return result;
    }

    using Expected = std::map<std::string, std::int64_t>;

    void set_score(const fs::path& out, const std::uint64_t p, const float value) {
        overwrite(out / score_format::SCORES, HEADER + p * sizeof(float), &value, sizeof(value));
    }

    void set_meta(const fs::path& out, const size_t offset, const double value) {
        overwrite(out / score_format::META_BIN, HEADER + offset, &value, sizeof(value));
    }

    // The first paper with a = 0, so changing it moves nothing the other checks see.
    static std::uint64_t uncited_paper(const fs::path& out) {
        const ScoreReader scores(out);
        for (std::uint64_t p = 0; p < scores.scores().size(); ++p) if (scores.scores()[p] == 0.0f) return p;
        ADD_FAILURE() << "no uncited paper";
        return 0;
    }
};

TEST_F(ScoreVerifierTest, ValidScoresPass) {
    const fs::path out = scored();
    const ScoreVerifyReport report = verify_pagerank(out);
    EXPECT_TRUE(report.ok());
    EXPECT_TRUE(report.loaded);
    EXPECT_EQ(failures(report), (Expected{{"files", 0}, {"values", 0}, {"total", 0}, {"report", 0}}));
    EXPECT_EQ(report.metadata.n, 40u);
}

TEST_F(ScoreVerifierTest, FilesThatDoNotLoadStopTheChecks) {
    const fs::path out = scored();
    fs::remove(out / score_format::SCORES);
    const ScoreVerifyReport report = verify_pagerank(out);
    EXPECT_FALSE(report.ok());
    EXPECT_FALSE(report.loaded);
    EXPECT_EQ(failures(report), (Expected{{"files", 1}, {"values", -1}, {"total", -1}, {"report", -1}}));
    ASSERT_FALSE(report.checks.empty() || report.checks[0].examples.empty());
    EXPECT_NE(report.checks[0].examples[0].find("compute-pagerank"), std::string::npos);
}

TEST_F(ScoreVerifierTest, BadValuesFailOnlyTheValuesCheck) {
    const fs::path out = scored();
    const std::uint64_t p = uncited_paper(out);
    set_score(out, p, std::numeric_limits<float>::quiet_NaN());
    EXPECT_EQ(failures(verify_pagerank(out)), (Expected{{"files", 0}, {"values", 1}, {"total", 0}, {"report", 0}}));
    set_score(out, p, -std::numeric_limits<float>::denorm_min());
    const ScoreVerifyReport report = verify_pagerank(out);
    EXPECT_EQ(failures(report), (Expected{{"files", 0}, {"values", 1}, {"total", 0}, {"report", 0}}));
    ASSERT_EQ(report.checks.size(), 4u);
    ASSERT_FALSE(report.checks[1].examples.empty());
    EXPECT_NE(report.checks[1].examples[0].find(std::format("paper {}", p)), std::string::npos);
}

TEST_F(ScoreVerifierTest, AWrongAlphaFailsOnlyTheTotal) {
    const fs::path out = scored();
    const double n_alpha = ScoreReader(out).metadata().n_alpha;
    set_meta(out, offsetof(PageRankMetadata, n_alpha), n_alpha + 1e-4);
    EXPECT_EQ(failures(verify_pagerank(out)), (Expected{{"files", 0}, {"values", 0}, {"total", 1}, {"report", 0}}));
    set_meta(out, offsetof(PageRankMetadata, n_alpha), n_alpha + 1e-8);
    EXPECT_TRUE(verify_pagerank(out).ok()) << "within the tolerance";
}

TEST_F(ScoreVerifierTest, MetadataThatDisagreesFailsTheReportOncePerField) {
    const fs::path out = scored();
    const PageRankMetadata meta = ScoreReader(out).metadata();
    set_meta(out, offsetof(PageRankMetadata, kappa), meta.kappa * 2);
    EXPECT_EQ(failures(verify_pagerank(out)), (Expected{{"files", 0}, {"values", 0}, {"total", 0}, {"report", 1}}));
    set_meta(out, offsetof(PageRankMetadata, max_score), meta.max_score + 1);
    const std::uint64_t nonzero = meta.nonzero + 1;
    overwrite(out / score_format::META_BIN, HEADER + offsetof(PageRankMetadata, nonzero), &nonzero, sizeof(nonzero));
    const ScoreVerifyReport report = verify_pagerank(out);
    EXPECT_EQ(failures(report), (Expected{{"files", 0}, {"values", 0}, {"total", 0}, {"report", 3}}));
    ASSERT_EQ(report.checks.size(), 4u);
    ASSERT_FALSE(report.checks[3].examples.empty());
    EXPECT_NE(report.checks[3].examples[0].find("nonzero"), std::string::npos);
}

TEST_F(ScoreVerifierTest, ScaledScoresFailTheTotalAndTheReport) {
    const fs::path out = scored();
    const ScoreReader before(out);
    std::vector<float> a(before.scores().begin(), before.scores().end());
    for (float& x : a) x *= 1.01f;
    write_bytes(out / score_format::SCORES, read_bytes(out / score_format::SCORES).data(), HEADER);
    std::ofstream(out / score_format::SCORES, std::ios::binary | std::ios::app)
        .write(reinterpret_cast<const char*>(a.data()), static_cast<std::streamsize>(a.size() * sizeof(float)));
    const auto f = failures(verify_pagerank(out));
    EXPECT_EQ(f.at("values"), 0);
    EXPECT_EQ(f.at("total"), 1);
    EXPECT_EQ(f.at("report"), 2) << "max_score and kappa move; nonzero does not";
}
