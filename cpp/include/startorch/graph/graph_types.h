#ifndef GRAPH_TYPES_H
#define GRAPH_TYPES_H

#include <cstdint>
#include <limits>

/**
 * @brief The one home of every width the citation graph stores or counts
 * (docs/pagerank.md §1.1).
 *
 * A node is a paper, numbered by its mapped id: its position in the profile's
 * doc-id lookup, the same number the lexical index uses as doc_id_t. The graph
 * stores it in 32 bits, half the index's width, because it stores one per
 * citation: about 2.8 billion on full-en, read in full on every PageRank
 * iteration. Edge counts and offsets stay 64-bit.
 *
 * Narrowing a mapped id is safe only when the profile has at most
 * MAX_NODE_COUNT papers, so every id fits; the graph build checks this before
 * writing anything, and never wraps.
 */
using node_t   = std::uint32_t;  // a paper's mapped id
using degree_t = std::uint32_t;  // one paper's references, after cleaning
using edge_t   = std::uint64_t;  // edge counts, and offsets into the edge array

// Papers with ids 0 .. MAX_NODE_COUNT - 1 fit in node_t.
inline constexpr std::uint64_t MAX_NODE_COUNT = std::uint64_t{std::numeric_limits<node_t>::max()} + 1;

static_assert(sizeof(node_t) == 4 && sizeof(degree_t) == 4 && sizeof(edge_t) == 8);
static_assert(MAX_NODE_COUNT == (std::uint64_t{1} << 32));

#endif
