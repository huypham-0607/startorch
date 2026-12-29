#ifndef VERIFY_CHECK_H
#define VERIFY_CHECK_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/**
 * @brief One property a verifier checks, and how often it fails. Shared by the
 * lexical index's verifier and the citation graph's.
 *
 * A failure is counted once per item that breaks the property (a term, a
 * paper, a file: each verifier says which), so failures says how much is
 * affected, and examples describes the first few.
 */
struct VerifyCheck {
    std::string name;                   // short id, e.g. "term order"
    std::string description;            // the property, in a sentence
    std::uint64_t failures = 0;
    std::vector<std::string> examples;  // the first VERIFY_MAX_EXAMPLES failures

    bool ok() const { return failures == 0; }
};

inline constexpr size_t VERIFY_MAX_EXAMPLES = 10;

// Counts one failure, keeping its message if fewer than VERIFY_MAX_EXAMPLES are kept.
inline void record_failure(VerifyCheck& check, std::string message) {
    if (check.examples.size() < VERIFY_MAX_EXAMPLES) check.examples.push_back(std::move(message));
    ++check.failures;
}

#endif
