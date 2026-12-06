#pragma once

#include <cstdint>
#include <string>

namespace TextNormalizer {

// Normalize UTF-8 transcript text into US ANSI keyboard-compatible ASCII.
// - Curly double/single quotes -> straight ASCII quotes
// - Em/en/minus dashes -> ASCII hyphen '-'
// - Unicode ellipsis -> "..."
// - Non-breaking & thin spaces -> ' '
// - Full-width ASCII (U+FF01..U+FF5E) and CJK punctuation -> ASCII equivalents
// - Strips zero-width & unsupported non-ASCII codepoints
// - Preserves capitalization, punctuation, and \n (handled per NewlineMode during HID typing)
// - Trims leading/trailing stray whitespace without adding a trailing newline
std::string normalizeForHid(const std::string& utf8Input);

// Deduplication helper: computes a lightweight FNV-1a 64-bit hash of text.
uint64_t hashText(const std::string& text);

}  // namespace TextNormalizer
