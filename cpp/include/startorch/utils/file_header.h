#ifndef FILE_HEADER_H
#define FILE_HEADER_H

#include <cstdint>
#include <type_traits>

/**
 * @brief The header at the start of every flat array file Startorch writes:
 * the lexical index's six data files (docs/lexical_opt.md §3.2) and the
 * citation graph's and PageRank's files (docs/pagerank.md §1.1, §1.3).
 *
 * Each file is one FileHeader, then a flat array of one element type. The
 * magic names the file, the version is its format's version, and the element
 * size catches a type change that was not rebuilt. Each format defines its own
 * magics and version; this header is only the shared shape.
 *
 * Values are in the machine's byte order; every machine that builds or serves
 * these files is little-endian x86-64.
 */
namespace file_format {
    // 16 bytes, so every array that follows starts 8-byte aligned and can be
    // read in place from a memory mapping.
    struct FileHeader {
        char magic[4];
        std::uint32_t version;
        std::uint32_t element_size;  // bytes per element; catches a type change without a rebuild
        std::uint32_t reserved;      // 0
    };
    static_assert(sizeof(FileHeader) == 16 && std::is_trivially_copyable_v<FileHeader>);
    static_assert(std::is_standard_layout_v<FileHeader>);
}

#endif
