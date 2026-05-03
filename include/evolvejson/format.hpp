#pragma once

namespace evolvejson {

/// @brief Pretty-print settings used when the library serialises a
/// JSON document to a string (for save to disk, log, or API response).
///
/// Mirrors the nlohmann `dump(indent, indentChar, ensureAscii, ...)` signature.
struct FormatOptions {
    /// Indent width in characters. -1 produces compact (single-line) output.
    int indent{ 4 };

    /// Character used for indentation (typically ' ' or '\t').
    char indentChar{ ' ' };

    /// If true, escapes all non-ASCII bytes as \uXXXX on dump.
    /// Default false — preserves UTF-8 as-is (matches nlohmann default).
    bool ensureAscii{ false };
};

} // namespace evolvejson
