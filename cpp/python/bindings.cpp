#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>
#include <pybind11/chrono.h>
#include <pybind11/numpy.h>
#include "startorch/lexical/query_engine.h"
#include "startorch/lexical/build_index.h"
#include "startorch/lexical/build_params.h"
#include "startorch/lexical/index_reader.h"
#include "startorch/lexical/index_verifier.h"
#include "startorch/lexical/file_names.h"
#include "startorch/graph/csc_builder.h"
#include "startorch/graph/graph_format.h"
#include "startorch/graph/graph_types.h"
#include "startorch/graph/graph_verifier.h"
#include "startorch/graph/pagerank.h"
#include "startorch/graph/score_file.h"
#include "startorch/graph/score_format.h"
#include "startorch/graph/score_verifier.h"

namespace py = pybind11;

// Python type checkers read python/src/startorch/_native/startorch_cpp.pyi, not
// this module. Keep that stub in sync with every change here.
PYBIND11_MODULE(startorch_cpp, m) {
    auto fn = m.def_submodule("file_names", "Centralized on-disk naming convention.");
    fn.attr("METADATA_TXT") = file_names::METADATA_TXT;
    fn.attr("METADATA_BIN") = file_names::METADATA_BIN;
    fn.attr("TERM_STRINGS") = file_names::TERM_STRINGS;
    fn.attr("TERM_INDEX") = file_names::TERM_INDEX;
    fn.attr("BLOCK_DOC_IDS") = file_names::BLOCK_DOC_IDS;
    fn.attr("BLOCK_ADDRS") = file_names::BLOCK_ADDRS;
    fn.attr("BLOCK_UBS") = file_names::BLOCK_UBS;
    fn.attr("DOC_LEN") = file_names::DOC_LEN;
    fn.def("posting_file_name", &file_names::posting_file_name, py::arg("file_index"));
    fn.def("partial_block_file_name", &file_names::partial_block_file_name, py::arg("block_index"));

    // Keyword defaults come from BuildParams, the only place they live.
    const BuildParams defaults;
    m.def(
        "build_index",
        [](const fs::path& token_dir, const fs::path& partial_dir, const fs::path& out_dir,
           float k1, float b, int block_size, size_t split_size, size_t mem_limit) {
            BuildParams params;
            params.k1 = k1;
            params.b = b;
            params.block_size = block_size;
            params.split_size = split_size;
            params.mem_limit = mem_limit;
            build_index(token_dir, partial_dir, out_dir, params);
        },
        py::arg("token_dir"), py::arg("partial_dir"), py::arg("out_dir"),
        py::arg("k1") = defaults.k1, py::arg("b") = defaults.b,
        py::arg("block_size") = defaults.block_size, py::arg("split_size") = defaults.split_size,
        py::arg("mem_limit") = defaults.mem_limit,
        "Build a complete index from token_dir's token_*.bin files, reading them once: "
        "SPIMI partial blocks go to partial_dir (leftover ones are removed first), "
        "document lengths are counted in the same pass, and the merged index is "
        "written to out_dir. Parameters are validated first; an out-of-range value "
        "raises ValueError."
    );

    // The constructor and both queries release the GIL while they run. Safe:
    // pybind11 converts the arguments to C++ before releasing it and converts
    // the result back after re-acquiring it, so no Python object is touched in
    // between. query()/query_exhaustive() are const and thread-safe (see
    // QueryEngine), so Python threads may call them on one engine at once.
    py::class_<QueryEngine>(
        m, "QueryEngine",
        "An opened index. Constructing it does the whole index load once; "
        "keep one engine and call query()/query_exhaustive() repeatedly. "
        "Thread-safe; the GIL is released while loading and searching."
    )
        .def(
            py::init<const fs::path&>(),
            py::arg("meta_path"),
            py::call_guard<py::gil_scoped_release>(),
            "Load the index whose metadata.bin is at meta_path."
        )
        .def(
            "query",
            &QueryEngine::query,
            py::arg("terms"), py::arg("k"),
            py::call_guard<py::gil_scoped_release>(),
            "Run a Block-Max WAND top-k BM25 query. Returns (results, elapsed): "
            "results is a list of (score, doc_id) pairs best-first, elapsed is "
            "this query's search time (index load not included)."
        )
        .def(
            "query_exhaustive",
            &QueryEngine::query_exhaustive,
            py::arg("terms"), py::arg("k"),
            py::call_guard<py::gil_scoped_release>(),
            "Like query, but scores every candidate document with no pruning. "
            "Same return shape. Ground truth for query: results must match "
            "exactly, only elapsed should differ."
        );

    m.def(
        "read_term_df_mapping",
        &read_term_df_mapping,
        py::arg("meta_path"),
        "Return a vector of (term, df) mapping."
    );

    py::class_<VerifyCheck>(m, "VerifyCheck", "One property verify_index checks, and how often it fails.")
        .def_readonly("name", &VerifyCheck::name, "Short id, e.g. 'term order'.")
        .def_readonly("description", &VerifyCheck::description, "The property, in a sentence.")
        .def_readonly("failures", &VerifyCheck::failures, "Terms (or files) that break it.")
        .def_readonly("examples", &VerifyCheck::examples, "The first few failures, described.")
        .def_property_readonly("ok", &VerifyCheck::ok, "True if nothing failed.");

    py::class_<VerifyReport>(m, "VerifyReport", "What verify_index found.")
        .def_readonly("meta_path", &VerifyReport::meta_path)
        .def_readonly("loaded", &VerifyReport::loaded, "False if the index did not load; then only the files check ran.")
        .def_readonly("checks", &VerifyReport::checks, "The checks that ran, in order.")
        .def_readonly("seconds", &VerifyReport::seconds)
        .def_property_readonly("term_count", [](const VerifyReport& r) { return r.metadata.term_count; })
        .def_property_readonly("block_count", [](const VerifyReport& r) { return r.metadata.block_count; })
        .def_property_readonly("n_docs", [](const VerifyReport& r) { return r.metadata.n_docs; })
        .def_property_readonly("posting_file_count", [](const VerifyReport& r) { return r.metadata.posting_file_count; })
        .def_property_readonly("ok", &VerifyReport::ok, "True if the index loaded and every check passed.");

    m.def(
        "verify_index",
        &verify_index,
        py::arg("meta_path"),
        py::call_guard<py::gil_scoped_release>(),
        "Check a finished index against every invariant the engine relies on. "
        "Never raises for a broken index: problems are in the returned report."
    );

    // The citation graph (docs/pagerank.md).
    auto gf = m.def_submodule("graph_format", "The citation graph's file names, format version and limits.");
    gf.attr("VERSION") = graph_format::VERSION;
    gf.attr("OFFSETS") = graph_format::OFFSETS;
    gf.attr("SOURCES") = graph_format::SOURCES;
    gf.attr("OUT_DEGREE") = graph_format::OUT_DEGREE;
    gf.attr("META_BIN") = graph_format::META_BIN;
    gf.attr("META_TXT") = graph_format::META_TXT;
    gf.attr("MAX_NODE_COUNT") = MAX_NODE_COUNT;
    gf.attr("DEFAULT_MAX_BUCKET_BYTES") = DEFAULT_MAX_BUCKET_BYTES;

    using graph_format::GraphMetadata;
    py::class_<GraphMetadata>(m, "GraphMetadata", "A citation graph's size, lookup ids and report (graph_meta.bin).")
        .def_readonly("n", &GraphMetadata::n, "Papers: the lookup's size.")
        .def_readonly("m", &GraphMetadata::m, "Edges.")
        .def_readonly("first_raw_id", &GraphMetadata::first_raw_id, "The lookup's first raw id.")
        .def_readonly("last_raw_id", &GraphMetadata::last_raw_id, "The lookup's last raw id.")
        .def_readonly("files", &GraphMetadata::files, "Corpus files extraction read.")
        .def_readonly("references", &GraphMetadata::references, "Reference ids read.")
        .def_readonly("outside", &GraphMetadata::outside, "References dropped: the cited paper is not in the profile.")
        .def_readonly("duplicates", &GraphMetadata::duplicates, "References dropped: listed again by the same paper.")
        .def_readonly("self_citations", &GraphMetadata::self_citations, "References dropped: a paper citing itself.")
        .def_readonly("papers_with_references", &GraphMetadata::papers_with_references)
        .def_readonly("dangling", &GraphMetadata::dangling, "Papers with out-degree 0.")
        .def_readonly("uncited", &GraphMetadata::uncited, "Papers with in-degree 0.")
        .def_readonly("max_in_degree", &GraphMetadata::max_in_degree)
        .def_readonly("max_out_degree", &GraphMetadata::max_out_degree)
        .def_property_readonly("papers_with_edges", [](const GraphMetadata& meta) { return meta.n - meta.dangling; })
        .def_property_readonly("became_dangling", &GraphMetadata::became_dangling,
                               "Papers that listed references but kept none.");

    // The counts are keyword arguments named like ReferenceCounts' fields, so
    // Python can pass **dataclasses.asdict(counts).
    const CscBuildInput csc_defaults;
    m.def(
        "build_csc",
        [](const fs::path& out_dir, const std::vector<fs::path>& bucket_files, std::uint64_t bucket_width,
           std::uint64_t n, std::int64_t first_raw_id, std::int64_t last_raw_id,
           std::uint64_t files, std::uint64_t papers, std::uint64_t papers_with_references,
           std::uint64_t papers_with_edges, std::uint64_t references, std::uint64_t outside,
           std::uint64_t duplicates, std::uint64_t self_citations, std::uint64_t edges,
           std::uint64_t max_bucket_bytes) {
            CscBuildInput input;
            input.bucket_files = bucket_files;
            input.bucket_width = bucket_width;
            input.n = n;
            input.first_raw_id = first_raw_id;
            input.last_raw_id = last_raw_id;
            input.counts = {files, papers, papers_with_references, papers_with_edges, references,
                            outside, duplicates, self_citations, edges};
            input.max_bucket_bytes = max_bucket_bytes;
            return build_csc(input, out_dir);
        },
        py::arg("out_dir"), py::arg("bucket_files"), py::arg("bucket_width"), py::arg("n"),
        py::arg("first_raw_id"), py::arg("last_raw_id"), py::kw_only(),
        py::arg("files"), py::arg("papers"), py::arg("papers_with_references"), py::arg("papers_with_edges"),
        py::arg("references"), py::arg("outside"), py::arg("duplicates"), py::arg("self_citations"),
        py::arg("edges"), py::arg("max_bucket_bytes") = csc_defaults.max_bucket_bytes,
        py::call_guard<py::gil_scoped_release>(),
        "Build the citation graph's CSC files in out_dir from extraction's bucket files. "
        "A bad input raises ValueError with out_dir untouched; a bucket file only an "
        "extraction bug could produce raises RuntimeError, and the files written are removed."
    );

    py::class_<GraphVerifyReport>(m, "GraphVerifyReport", "What verify_graph found.")
        .def_readonly("dir", &GraphVerifyReport::dir)
        .def_readonly("loaded", &GraphVerifyReport::loaded, "False if the graph did not load; then only the files check ran.")
        .def_readonly("metadata", &GraphVerifyReport::metadata, "graph_meta.bin's contents; valid only when loaded.")
        .def_readonly("checks", &GraphVerifyReport::checks, "The checks that ran, in order.")
        .def_readonly("seconds", &GraphVerifyReport::seconds)
        .def_property_readonly("ok", &GraphVerifyReport::ok, "True if the graph loaded and every check passed.");

    m.def(
        "verify_graph",
        &verify_graph,
        py::arg("dir"),
        py::call_guard<py::gil_scoped_release>(),
        "Check a finished citation graph against every property PageRank relies on. "
        "Never raises for a broken graph: problems are in the returned report."
    );

    auto sf = m.def_submodule("score_format", "The PageRank score files' names and format version.");
    sf.attr("VERSION") = score_format::VERSION;
    sf.attr("SCORES") = score_format::SCORES;
    sf.attr("META_BIN") = score_format::META_BIN;
    sf.attr("META_TXT") = score_format::META_TXT;
    sf.attr("ITERATIONS") = score_format::ITERATIONS;
    sf.attr("TMP_SUFFIX") = score_format::TMP_SUFFIX;

    py::class_<IterationStats>(m, "IterationStats", "One PageRank iteration, as logged to iterations.csv.")
        .def_readonly("iteration", &IterationStats::iteration)
        .def_readonly("l1_change", &IterationStats::l1_change, "The L1 change of the full score s + alpha.")
        .def_readonly("ratio", &IterationStats::ratio, "l1_change over the previous one; NaN on the first iteration.")
        .def_readonly("alpha", &IterationStats::alpha)
        .def_readonly("dangling_mass", &IterationStats::dangling_mass)
        .def_readonly("mass_error", &IterationStats::mass_error, "The total score minus 1.")
        .def_readonly("max_score", &IterationStats::max_score, "The largest n * x.")
        .def_readonly("pass1_seconds", &IterationStats::pass1_seconds)
        .def_readonly("pass2_seconds", &IterationStats::pass2_seconds)
        .def_readonly("edges_per_second", &IterationStats::edges_per_second);

    py::class_<PageRankResult>(m, "PageRankResult", "A converged PageRank run. A paper's full score is s[p] + alpha.")
        // A view of the result's own array, which it keeps alive: no copy of
        // the n doubles.
        .def_property_readonly("s", [](py::object self) {
            const PageRankResult& r = self.cast<const PageRankResult&>();
            py::array_t<double> view(static_cast<py::ssize_t>(r.s.size()), r.s.data(), self);
            py::detail::array_proxy(view.ptr())->flags &= ~py::detail::npy_api::NPY_ARRAY_WRITEABLE_;
            return view;
        }, "The part of each score from citations, as a read-only float64 array.")
        .def_readonly("alpha", &PageRankResult::alpha, "The part every paper gets.")
        .def_readonly("iterations", &PageRankResult::iterations)
        .def_readonly("final_change", &PageRankResult::final_change)
        .def_readonly("history", &PageRankResult::history, "Every iteration, in order.")
        .def_readonly("seconds", &PageRankResult::seconds);

    m.attr("ITERATIONS_CSV_HEADER") = ITERATIONS_CSV_HEADER;
    const PageRankParams pagerank_defaults;
    m.def(
        "compute_pagerank",
        [](const fs::path& graph_dir, double follow_prob, double tolerance, int max_iterations, int threads,
           std::uint64_t chunks, const std::optional<fs::path>& csv_path) {
            PageRankParams params;
            params.follow_prob = follow_prob;
            params.tolerance = tolerance;
            params.max_iterations = max_iterations;
            params.threads = threads;
            params.chunks = chunks;
            py::gil_scoped_release release;
            const GraphReader graph(graph_dir);
            return compute_pagerank(graph, params, csv_path);
        },
        py::arg("graph_dir"), py::kw_only(),
        py::arg("follow_prob") = pagerank_defaults.follow_prob, py::arg("tolerance") = pagerank_defaults.tolerance,
        py::arg("max_iterations") = pagerank_defaults.max_iterations, py::arg("threads") = pagerank_defaults.threads,
        py::arg("chunks") = pagerank_defaults.chunks, py::arg("csv_path") = std::nullopt,
        "Run PageRank on the graph in graph_dir. Releases the GIL while it runs. "
        "Raises ValueError for parameters out of range, RuntimeError if the graph is corrupt, "
        "a run check fails, or the tolerance is not reached within max_iterations."
    );

    using score_format::PageRankMetadata;
    py::class_<PageRankMetadata>(m, "PageRankMetadata",
                                 "Saved PageRank scores' graph, settings and summary (pagerank_meta.bin). "
                                 "A paper's full score is (a + n_alpha) / n.")
        .def_readonly("n", &PageRankMetadata::n, "Papers: the lookup's size.")
        .def_readonly("m", &PageRankMetadata::m, "The graph's edges.")
        .def_readonly("first_raw_id", &PageRankMetadata::first_raw_id, "The lookup's first raw id.")
        .def_readonly("last_raw_id", &PageRankMetadata::last_raw_id, "The lookup's last raw id.")
        .def_readonly("follow_prob", &PageRankMetadata::follow_prob)
        .def_readonly("tolerance", &PageRankMetadata::tolerance)
        .def_readonly("max_iterations", &PageRankMetadata::max_iterations)
        .def_readonly("iterations", &PageRankMetadata::iterations)
        .def_readonly("final_change", &PageRankMetadata::final_change, "The last L1 change, at most tolerance.")
        .def_readonly("n_alpha", &PageRankMetadata::n_alpha, "n times alpha, the score part every paper gets.")
        .def_readonly("kappa", &PageRankMetadata::kappa, "The lower median of the non-zero a values; 0 if none.")
        .def_readonly("nonzero", &PageRankMetadata::nonzero, "Papers with a > 0: the cited ones.")
        .def_readonly("max_score", &PageRankMetadata::max_score, "The largest a.");

    m.def(
        "compute_scores",
        [](const fs::path& graph_dir, const fs::path& out_dir, double follow_prob, double tolerance,
           int max_iterations, int threads, std::uint64_t chunks) {
            PageRankParams params;
            params.follow_prob = follow_prob;
            params.tolerance = tolerance;
            params.max_iterations = max_iterations;
            params.threads = threads;
            params.chunks = chunks;
            py::gil_scoped_release release;
            return compute_scores(graph_dir, out_dir, params);
        },
        py::arg("graph_dir"), py::arg("out_dir"), py::kw_only(),
        py::arg("follow_prob") = pagerank_defaults.follow_prob, py::arg("tolerance") = pagerank_defaults.tolerance,
        py::arg("max_iterations") = pagerank_defaults.max_iterations, py::arg("threads") = pagerank_defaults.threads,
        py::arg("chunks") = pagerank_defaults.chunks,
        "Run PageRank on the graph in graph_dir and save pagerank.bin, its metadata (last) and "
        "iterations.csv in out_dir. Releases the GIL. A failed run raises before anything but "
        "iterations.csv is written: ValueError for parameters out of range, RuntimeError otherwise."
    );

    m.def(
        "read_pagerank_metadata",
        &score_format::read_pagerank_metadata,
        py::arg("path"),
        "Read pagerank_meta.bin as stored. Raises RuntimeError if it is missing or not this format."
    );

    py::class_<ScoreVerifyReport>(m, "ScoreVerifyReport", "What verify_pagerank found.")
        .def_readonly("dir", &ScoreVerifyReport::dir)
        .def_readonly("loaded", &ScoreVerifyReport::loaded, "False if the scores did not load; then only the files check ran.")
        .def_readonly("metadata", &ScoreVerifyReport::metadata, "pagerank_meta.bin's contents; valid only when loaded.")
        .def_readonly("checks", &ScoreVerifyReport::checks, "The checks that ran, in order.")
        .def_readonly("seconds", &ScoreVerifyReport::seconds)
        .def_property_readonly("ok", &ScoreVerifyReport::ok, "True if the scores loaded and every check passed.");

    m.def(
        "verify_pagerank",
        &verify_pagerank,
        py::arg("dir"),
        py::call_guard<py::gil_scoped_release>(),
        "Check saved PageRank scores, without the graph. "
        "Never raises for broken scores: problems are in the returned report."
    );

    m.def(
        "read_graph_metadata",
        &graph_format::read_graph_metadata,
        py::arg("path"),
        "Read a graph's graph_meta.bin. Raises RuntimeError if it is missing or not this format."
    );
}
