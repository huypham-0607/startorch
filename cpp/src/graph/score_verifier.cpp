#include "startorch/graph/score_verifier.h"
#include "startorch/graph/score_file.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <memory>

namespace fs = std::filesystem;
using score_format::PageRankMetadata;

namespace {
    void check_values(const ScoreReader& scores, VerifyCheck& check) {
        const auto a = scores.scores();
        for (std::uint64_t p = 0; p < a.size(); ++p) {
            if (!std::isfinite(a[p]) || a[p] < 0.0f) {
                record_failure(check, std::format("paper {}: a = {}", p, a[p]));
            }
        }
    }

    void check_total(const PageRankMetadata& meta, const ScoreSummary& summary, VerifyCheck& check) {
        const double total = summary.total / static_cast<double>(meta.n) + meta.n_alpha;
        if (!(std::abs(total - 1.0) <= TOTAL_TOLERANCE)) {
            record_failure(check, std::format(
                "sum of a / n + n_alpha = {} / {} + {} = {:.12f}, more than {} from 1",
                summary.total, meta.n, meta.n_alpha, total, TOTAL_TOLERANCE
            ));
        }
    }

    void check_report(const PageRankMetadata& meta, const ScoreSummary& summary, VerifyCheck& check) {
        auto expect = [&](const char* field, const auto stored, const auto counted) {
            if (stored != counted) {
                record_failure(check, std::format("{} is {} in pagerank_meta.bin, but {} in the scores",
                                                  field, stored, counted));
            }
        };
        expect("nonzero", meta.nonzero, summary.nonzero);
        expect("max_score", meta.max_score, summary.max_score);
        expect("kappa", meta.kappa, summary.kappa);
    }
}

bool ScoreVerifyReport::ok() const {
    return loaded && std::all_of(checks.begin(), checks.end(), [](const VerifyCheck& check) { return check.ok(); });
}

ScoreVerifyReport verify_pagerank(const fs::path& dir) {
    const auto start = std::chrono::steady_clock::now();
    Logger logger(__FILE_NAME__, Logger::INFO);
    logger.log(std::format("Verifying the PageRank scores in {}.", dir.string()));

    ScoreVerifyReport report;
    report.dir = dir;
    auto finish = [&]() {
        report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::uint64_t failures = 0;
        for (const VerifyCheck& check : report.checks) failures += check.failures;
        logger.log(std::format("Verified in {:.1f} s: {} failures.", report.seconds, failures));
        return report;
    };

    VerifyCheck files{"files", "pagerank_meta.bin describes a converged run, and pagerank.bin holds n scores"};
    std::unique_ptr<ScoreReader> reader;
    try {
        reader = std::make_unique<ScoreReader>(dir);
    } catch (const std::exception& e) {
        record_failure(files, e.what());
    }
    report.checks.push_back(std::move(files));
    if (!reader) return finish();
    report.loaded = true;
    report.metadata = reader->metadata();

    VerifyCheck values{"values", "Every score is finite and not negative"};
    check_values(*reader, values);
    report.checks.push_back(std::move(values));

    const ScoreSummary summary = summarize_scores(reader->scores());
    VerifyCheck total{"total", "The scores add up to 1: sum of a / n + n_alpha"};
    check_total(reader->metadata(), summary, total);
    report.checks.push_back(std::move(total));

    VerifyCheck counts{"report", "pagerank_meta.bin's nonzero, max_score and kappa match the scores"};
    check_report(reader->metadata(), summary, counts);
    report.checks.push_back(std::move(counts));
    return finish();
}
