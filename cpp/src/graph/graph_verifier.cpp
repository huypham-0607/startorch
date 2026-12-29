#include "startorch/graph/graph_verifier.h"
#include "startorch/graph/graph_reader.h"
#include "startorch/graph/graph_types.h"
#include "startorch/utils/logger.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <string>

namespace fs = std::filesystem;
using graph_format::GraphMetadata;

namespace {
    void check_offsets(const GraphReader& graph, VerifyCheck& check) {
        const auto offsets = graph.offsets();
        const std::uint64_t n = graph.metadata().n, m = graph.metadata().m;
        if (offsets[0] != 0) record_failure(check, std::format("offsets[0] is {}, not 0", offsets[0]));
        for (std::uint64_t p = 0; p < n; ++p) {
            if (offsets[p + 1] < offsets[p]) {
                record_failure(check, std::format(
                    "paper {}: its range ends at offsets[{}] = {}, before it starts at offsets[{}] = {}",
                    p, p + 1, offsets[p + 1], p, offsets[p]
                ));
            }
        }
        if (offsets[n] != m) record_failure(check, std::format("offsets[n] = offsets[{}] is {}, not m = {}", n, offsets[n], m));
    }

    // Needs valid offsets. Also recounts out-degrees, for the next check.
    void check_sources(const GraphReader& graph, VerifyCheck& check, std::vector<degree_t>& recount) {
        const auto offsets = graph.offsets();
        const auto sources = graph.sources();
        const std::uint64_t n = graph.metadata().n;
        for (std::uint64_t cited = 0; cited < n; ++cited) {
            std::string problem;
            for (edge_t e = offsets[cited]; e < offsets[cited + 1]; ++e) {
                const node_t citing = sources[e];
                if (problem.empty()) {
                    if (citing >= n) {
                        problem = std::format("citing id {} is at or above n = {} (edge {})", citing, n, e);
                    } else if (citing == cited) {
                        problem = std::format("lists itself as a citing paper (edge {})", e);
                    } else if (e > offsets[cited] && citing <= sources[e - 1]) {
                        problem = std::format("citing ids are not strictly increasing: {} then {} (edges {} and {})",
                                              sources[e - 1], citing, e - 1, e);
                    }
                }
                if (citing < n && recount[citing] < std::numeric_limits<degree_t>::max()) ++recount[citing];
            }
            if (!problem.empty()) record_failure(check, std::format("cited paper {}: {}", cited, problem));
        }
    }

    void check_out_degrees(const GraphReader& graph, VerifyCheck& check, const std::vector<degree_t>& recount) {
        const auto out_degree = graph.out_degree();
        std::uint64_t total = 0;
        for (std::uint64_t p = 0; p < out_degree.size(); ++p) {
            total += out_degree[p];
            if (out_degree[p] != recount[p]) {
                record_failure(check, std::format(
                    "paper {}: out_degree.bin says {}, but it is a citing paper {} times in sources.bin",
                    p, out_degree[p], recount[p]
                ));
            }
        }
        if (total != graph.metadata().m) {
            record_failure(check, std::format("out-degrees add up to {}, not m = {}", total, graph.metadata().m));
        }
    }

    // Needs valid offsets.
    void check_report(const GraphReader& graph, VerifyCheck& check) {
        const GraphMetadata& meta = graph.metadata();
        const auto offsets = graph.offsets();
        const auto out_degree = graph.out_degree();
        std::uint64_t dangling = 0, uncited = 0, max_in = 0, max_out = 0;
        for (std::uint64_t p = 0; p < meta.n; ++p) {
            const std::uint64_t in = offsets[p + 1] - offsets[p];
            uncited += in == 0;
            max_in = std::max(max_in, in);
            dangling += out_degree[p] == 0;
            max_out = std::max<std::uint64_t>(max_out, out_degree[p]);
        }
        auto expect = [&](const char* field, const std::uint64_t stored, const std::uint64_t counted) {
            if (stored != counted) {
                record_failure(check, std::format("{} is {} in graph_meta.bin, but {} in the graph", field, stored, counted));
            }
        };
        expect("dangling", meta.dangling, dangling);
        expect("uncited", meta.uncited, uncited);
        expect("max_in_degree", meta.max_in_degree, max_in);
        expect("max_out_degree", meta.max_out_degree, max_out);
        if (meta.outside + meta.duplicates + meta.self_citations + meta.m != meta.references) {
            record_failure(check, std::format(
                "{} outside + {} duplicates + {} self-citations + {} edges is not the {} references read",
                meta.outside, meta.duplicates, meta.self_citations, meta.m, meta.references
            ));
        }
        if (meta.papers_with_references < meta.n - meta.dangling) {
            record_failure(check, std::format(
                "{} papers listed references, fewer than the {} papers with edges",
                meta.papers_with_references, meta.n - meta.dangling
            ));
        }
    }
}

bool GraphVerifyReport::ok() const {
    return loaded && std::all_of(checks.begin(), checks.end(), [](const VerifyCheck& check) { return check.ok(); });
}

GraphVerifyReport verify_graph(const fs::path& dir) {
    const auto start = std::chrono::steady_clock::now();
    Logger logger(__FILE_NAME__, Logger::INFO);
    logger.log(std::format("Verifying the graph in {}.", dir.string()));

    GraphVerifyReport report;
    report.dir = dir;
    auto finish = [&]() {
        report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::uint64_t failures = 0;
        for (const VerifyCheck& check : report.checks) failures += check.failures;
        logger.log(std::format("Verified in {:.1f} s: {} failures.", report.seconds, failures));
        return report;
    };

    VerifyCheck files{"files", "graph_meta.bin and the three arrays load: headers, and sizes against n and m"};
    std::unique_ptr<GraphReader> reader;
    try {
        reader = std::make_unique<GraphReader>(dir);
    } catch (const std::exception& e) {
        record_failure(files, e.what());
    }
    report.checks.push_back(std::move(files));
    if (!reader) return finish();
    report.loaded = true;
    report.metadata = reader->metadata();

    VerifyCheck offsets{"offsets", "offsets start at 0, never decrease, and end at m"};
    check_offsets(*reader, offsets);
    const bool ranges_valid = offsets.ok();
    report.checks.push_back(std::move(offsets));
    // Every later check reads each paper's range of sources.
    if (!ranges_valid) return finish();

    VerifyCheck sources{"sources", "Each cited paper's citing ids are below n, not itself, and strictly increasing"};
    std::vector<degree_t> recount(reader->metadata().n, 0);
    check_sources(*reader, sources, recount);
    report.checks.push_back(std::move(sources));

    VerifyCheck degrees{"out-degrees", "out_degree.bin matches a recount from sources.bin, and adds up to m"};
    check_out_degrees(*reader, degrees, recount);
    report.checks.push_back(std::move(degrees));

    VerifyCheck counts{"report", "graph_meta.bin's counts match the graph, and extraction's counts add up"};
    check_report(*reader, counts);
    report.checks.push_back(std::move(counts));
    return finish();
}
