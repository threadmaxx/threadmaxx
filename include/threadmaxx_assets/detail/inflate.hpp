#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "../types.hpp"

namespace threadmaxx::assets::detail {

// Minimal RFC1950 zlib + RFC1951 DEFLATE decoder. Used by the PNG
// loader. Supports the three block types: stored, fixed Huffman, and
// dynamic Huffman.
//
// `in` is the zlib stream (CMF/FLG header + DEFLATE payload + ADLER32).
// Set `wrapped=false` to consume a raw DEFLATE stream with no zlib
// wrapper (the rare bare-DEFLATE case; PNG always sets wrapped=true).
//
// AUDIT §11 / S2 — `maxOutput` caps the decompressed size. DEFLATE
// back-references let a tiny stream expand without bound ("zip bomb"),
// so decompressing untrusted input MUST have a ceiling. The default is a
// generous absolute cap that protects bare callers; callers that know
// the expected size (e.g. the PNG loader, from the IHDR dimensions)
// should pass a tight bound. Decode fails with ErrorCode::ParseError the
// moment the cap would be exceeded.
inline constexpr std::size_t kDefaultInflateMaxOutput =
    std::size_t{512} << 20;  // 512 MiB

ErrorCode inflate(std::span<const std::byte> in,
                  std::vector<std::byte>& out,
                  bool wrapped = true,
                  std::size_t maxOutput = kDefaultInflateMaxOutput);

} // namespace threadmaxx::assets::detail
