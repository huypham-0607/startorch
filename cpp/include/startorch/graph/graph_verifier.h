#ifndef GRAPH_VERIFIER_H
#define GRAPH_VERIFIER_H

#include "startorch/graph/graph_format.h"
#include "startorch/utils/verify_check.h"

#include <filesystem>
#include <vector>

/**
 * @brief What verify_graph found. checks lists the checks that ran, in order:
 * only "files" when the graph does not load (loaded is false), and only
 * "files" and "offsets" when the offsets are broken.
 */
struct GraphVerifyReport {
    std::filesystem::path dir;
    bool loaded = false;
    graph_format::GraphMetadata metadata;  // valid only when loaded
    std::vector<VerifyCheck> checks;
    double seconds = 0.0;

    bool ok() const;
};

/**
 * @brief Check a finished citation graph against every property PageRank
 * relies on (docs/pagerank.md §3.1). The build runs it; run it again after
 * every copy to another machine.
 *
 * 1. files: graph_meta.bin and the three arrays load (GraphReader): headers,
 *    and sizes against n and m. Failed once; nothing else runs after it.
 * 2. offsets: offsets[0] = 0, offsets never decrease, and offsets[n] = m.
 *    Failed once per paper whose range ends before it starts, and once for
 *    each wrong end. The later checks read each paper's range, so they run
 *    only if this one passes.
 * 3. sources: in each cited paper's range, every citing id is below n, is not
 *    the cited paper, and is strictly greater than the one before, which also
 *    rules out repeats. Failed once per cited paper.
 * 4. out-degrees: out_degree.bin matches a recount from sources, and adds up
 *    to m. Failed once per paper that differs, and once for a wrong total.
 * 5. report: graph_meta.bin's dangling, uncited, largest in- and out-degree
 *    match a recount, and extraction's counts add up. Failed once per field.
 *
 * The lookup check (n and the first and last raw ids against doc_ids.bin)
 * runs in Python: C++ never opens the lookup.
 *
 * One sequential pass over each array. Memory: the mapped files, plus n × 4
 * bytes for the recount.
 *
 * Never throws for a broken graph: problems go in the report.
 */
GraphVerifyReport verify_graph(const std::filesystem::path& dir);

#endif
