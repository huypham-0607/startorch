#ifndef INDEX_VERIFIER_H
#define INDEX_VERIFIER_H

#include "startorch/lexical/index_types.h"
#include "startorch/lexical/merge_inverted_blocks.h"
#include "startorch/utils/verify_check.h"

#include <filesystem>
#include <string>
#include <vector>

// VerifyCheck (utils/verify_check.h): failures are counted once per term that
// breaks a property, once per file for the load check and for posting bytes no
// term covers.

/**
 * @brief What verify_index found. checks lists the checks that ran, in order;
 * when the index does not load, only the first ("files") ran, and loaded is
 * false.
 */
struct VerifyReport {
    std::filesystem::path meta_path;
    bool loaded = false;
    IndexMetadata metadata;             // valid only when loaded
    std::vector<VerifyCheck> checks;
    double seconds = 0.0;

    bool ok() const;
};

/**
 * @brief Check a finished index against every invariant the engine relies on
 * (docs/lexical_opt.md §5.2). Run after every build and after every copy to
 * another machine.
 *
 * 1. files: every file's header, its size against metadata.bin's counts, the
 *    sentinel, and the length count against N (IndexReader's load checks).
 * 2. term strings: each term's bytes follow the previous term's, and are not
 *    empty.
 * 3. term order: terms are strictly increasing in byte order.
 * 4. block ranges: the first term starts at block 0, every term has at least
 *    one block, and its block count fits its document count and block_size.
 * 5. block doc ids: within each term they increase, are below N, and name a
 *    document with a nonzero length.
 * 6. postings: terms' byte ranges tile each posting file in order, from byte 0
 *    to its end, with no gap or overlap, so a posting file no term uses must be
 *    empty; each term's block addresses increase and end before its end_addr.
 *    This is the merge's layout, stricter than "every address is inside its
 *    file": it also catches stray or missing bytes.
 * 7. upper bounds: every bound is finite and not negative, and each term's
 *    bound is at least every one of its block bounds.
 *
 * One sequential pass over the term and block arrays, reading the mapped files
 * only; the posting files' contents are not read.
 *
 * Never throws for a broken index: problems go in the report.
 */
VerifyReport verify_index(const std::filesystem::path& meta_path);

#endif
