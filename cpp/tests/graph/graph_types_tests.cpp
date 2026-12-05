#include "startorch/graph/graph_types.h"
#include "startorch/lexical/index_format.h"
#include "startorch/lexical/index_types.h"
#include "startorch/utils/file_header.h"

#include <cstddef>
#include <type_traits>
#include <gtest/gtest.h>

// The header moved to utils/ for the graph's files; the lexical index must
// still see the identical type, so its files' layout cannot change.
TEST(FileHeaderTest, LexicalIndexUsesTheSharedHeader) {
    EXPECT_TRUE((std::is_same_v<index_format::FileHeader, file_format::FileHeader>));
}

// Pinned field by field: index format 3 files on disk were written with this layout.
TEST(FileHeaderTest, LayoutIsPinned) {
    EXPECT_EQ(sizeof(file_format::FileHeader), 16u);
    EXPECT_EQ(offsetof(file_format::FileHeader, magic), 0u);
    EXPECT_EQ(offsetof(file_format::FileHeader, version), 4u);
    EXPECT_EQ(offsetof(file_format::FileHeader, element_size), 8u);
    EXPECT_EQ(offsetof(file_format::FileHeader, reserved), 12u);
}

TEST(GraphTypesTest, EveryIdBelowTheNodeLimitFitsANode) {
    EXPECT_EQ(MAX_NODE_COUNT, 4'294'967'296ull);
    const doc_id_t largest = MAX_NODE_COUNT - 1;
    EXPECT_EQ(static_cast<doc_id_t>(static_cast<node_t>(largest)), largest);
}

// Why the build must check n before narrowing: the first id past the limit
// would silently become paper 0.
TEST(GraphTypesTest, AnIdAtTheNodeLimitWouldWrapToZero) {
    const doc_id_t first_too_large = MAX_NODE_COUNT;
    EXPECT_EQ(static_cast<node_t>(first_too_large), 0u);
}

TEST(GraphTypesTest, EdgeCountsAreAsWideAsTheIndexCounts) {
    EXPECT_EQ(sizeof(edge_t), sizeof(count_t));
    EXPECT_TRUE(std::is_unsigned_v<node_t> && std::is_unsigned_v<degree_t> && std::is_unsigned_v<edge_t>);
}
