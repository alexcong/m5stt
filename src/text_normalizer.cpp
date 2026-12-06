#include "text_normalizer.h"

#include <cstdint>

namespace TextNormalizer {

namespace {

// Decode one UTF-8 codepoint starting at s[pos], advancing pos.
// Returns U+FFFD on invalid byte sequences.
uint32_t nextCodepoint(const std::string& s, size_t& pos) {
    const size_t n = s.size();
    uint8_t c0 = static_cast<uint8_t>(s[pos++]);
    if (c0 < 0x80) {
        return c0;
    }
    if ((c0 & 0xE0) == 0xC0 && pos < n) {
        uint8_t c1 = static_cast<uint8_t>(s[pos]);
        if ((c1 & 0xC0) == 0x80) {
            pos++;
            uint32_t cp = ((c0 & 0x1F) << 6) | (c1 & 0x3F);
            return (cp >= 0x80) ? cp : 0xFFFD;  // Reject overlong
        }
        return 0xFFFD;
    }
    if ((c0 & 0xF0) == 0xE0 && pos + 1 < n) {
        uint8_t c1 = static_cast<uint8_t>(s[pos]);
        uint8_t c2 = static_cast<uint8_t>(s[pos + 1]);
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
            pos += 2;
            uint32_t cp = ((c0 & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
            return (cp >= 0x800) ? cp : 0xFFFD;
        }
        return 0xFFFD;
    }
    if ((c0 & 0xF8) == 0xF0 && pos + 2 < n) {
        uint8_t c1 = static_cast<uint8_t>(s[pos]);
        uint8_t c2 = static_cast<uint8_t>(s[pos + 1]);
        uint8_t c3 = static_cast<uint8_t>(s[pos + 2]);
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
            pos += 3;
            uint32_t cp = ((c0 & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
            return (cp >= 0x10000 && cp <= 0x10FFFF) ? cp : 0xFFFD;
        }
        return 0xFFFD;
    }
    return 0xFFFD;
}

}  // namespace

std::string normalizeForHid(const std::string& utf8Input) {
    std::string out;
    out.reserve(utf8Input.size());

    size_t pos = 0;
    while (pos < utf8Input.size()) {
        uint32_t cp = nextCodepoint(utf8Input, pos);

        // Normalize CRLF / CR to LF
        if (cp == '\r') {
            if (pos < utf8Input.size() && utf8Input[pos] == '\n') {
                pos++;
            }
            out.push_back('\n');
            continue;
        }
        if (cp == '\n') {
            out.push_back('\n');
            continue;
        }
        if (cp == '\t') {
            out.push_back(' ');  // Replace Tab with space to avoid unexpected UI focus jumps
            continue;
        }

        // Standard printable ASCII
        if (cp >= 0x20 && cp <= 0x7E) {
            out.push_back(static_cast<char>(cp));
            continue;
        }

        // Full-width ASCII variants (U+FF01 '！' .. U+FF5E '～') -> ASCII 0x21..0x7E
        if (cp >= 0xFF01 && cp <= 0xFF5E) {
            out.push_back(static_cast<char>(cp - 0xFEE0));
            continue;
        }

        // Unicode normalization table
        switch (cp) {
            // Curly single quotes, apostrophes, primes
            case 0x2018:  // ‘
            case 0x2019:  // ’
            case 0x201A:  // ‚
            case 0x201B:  // ‛
            case 0x2032:  // ′
            case 0x2039:  // ‹
            case 0x203A:  // ›
                out.push_back('\'');
                break;

            // Curly double quotes, guillemets, CJK corner quotes
            case 0x201C:  // “
            case 0x201D:  // ”
            case 0x201E:  // „
            case 0x201F:  // ‟
            case 0x2033:  // ″
            case 0x00AB:  // «
            case 0x00BB:  // »
            case 0x300C:  // 「
            case 0x300D:  // 」
            case 0x300E:  // 『
            case 0x300F:  // 』
                out.push_back('"');
                break;

            // CJK brackets
            case 0x3010:  // 【
                out.push_back('[');
                break;
            case 0x3011:  // 】
                out.push_back(']');
                break;
            case 0x300A:  // 《
                out.push_back('<');
                break;
            case 0x300B:  // 》
                out.push_back('>');
                break;

            // Hyphens, en-dash, em-dash, horizontal bar, minus sign
            case 0x2010:
            case 0x2011:
            case 0x2012:
            case 0x2013:  // – (en dash)
            case 0x2014:  // — (em dash)
            case 0x2015:
            case 0x2212:  // − (minus)
                out.push_back('-');
                break;

            // Ellipsis
            case 0x2026:  // …
                out.append("...");
                break;

            // Non-breaking & Unicode spaces
            case 0x00A0:
            case 0x1680:
            case 0x2000:
            case 0x2001:
            case 0x2002:
            case 0x2003:
            case 0x2004:
            case 0x2005:
            case 0x2006:
            case 0x2007:
            case 0x2008:
            case 0x2009:
            case 0x200A:
            case 0x202F:
            case 0x205F:
            case 0x3000:
                out.push_back(' ');
                break;

            // Bullet points -> ASCII hyphen
            case 0x2022:
            case 0x25E6:
            case 0x2023:
                out.push_back('-');
                break;

            // CJK period & enumeration comma
            case 0x3002:  // 。
                out.push_back('.');
                break;
            case 0x3001:  // 、
                out.push_back(',');
                break;

            // Zero-width / BOM / emoji / unsupported non-ASCII: strip cleanly
            case 0x200B:
            case 0x200C:
            case 0x200D:
            case 0xFEFF:
            default:
                break;
        }
    }

    // Trim leading/trailing spaces and newlines (never auto-add trailing Enter)
    size_t start = 0;
    while (start < out.size() && (out[start] == ' ' || out[start] == '\t' || out[start] == '\n')) {
        start++;
    }
    size_t end = out.size();
    while (end > start && (out[end - 1] == ' ' || out[end - 1] == '\t' || out[end - 1] == '\n')) {
        end--;
    }

    return out.substr(start, end - start);
}

uint64_t hashText(const std::string& text) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : text) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

}  // namespace TextNormalizer
