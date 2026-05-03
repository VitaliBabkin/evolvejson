#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "format.hpp"

namespace evolvejson {

using Json = nlohmann::ordered_json;

namespace detail {

/// Transparent case-insensitive hash — lets `unordered_set<std::string,
/// CiHash, CiEq>::contains(std::string_view)` work without allocating
/// a temporary lowercase `std::string` per lookup.
struct CiHash {
    using is_transparent = void;

    std::size_t operator()(std::string_view s) const noexcept {
        // FNV-1a over lowercase bytes — stable across platforms and
        // allocates nothing.
        constexpr std::size_t offset = 1469598103934665603ULL;
        constexpr std::size_t prime = 1099511628211ULL;
        std::size_t h = offset;
        for (char c : s) {
            const auto lc = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
            h ^= lc;
            h *= prime;
        }
        return h;
    }

    std::size_t operator()(const std::string& s) const noexcept {
        return (*this)(std::string_view{ s });
    }

    std::size_t operator()(const char* s) const noexcept {
        return (*this)(std::string_view{ s });
    }
};

/// Transparent case-insensitive equality — same purpose as `CiHash`.
struct CiEq {
    using is_transparent = void;

    bool operator()(std::string_view a, std::string_view b) const noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto la = std::tolower(static_cast<unsigned char>(a[i]));
            const auto lb = std::tolower(static_cast<unsigned char>(b[i]));
            if (la != lb) {
                return false;
            }
        }
        return true;
    }
};

using SecretSet = std::unordered_set<std::string, CiHash, CiEq>;

inline void maskInPlace(Json& j, const SecretSet& secrets) {
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            // Heterogeneous lookup via string_view — zero allocation.
            if (secrets.contains(std::string_view{ it.key() })) {
                if (!it.value().is_null()) {
                    it.value() = "***";
                }
            } else {
                maskInPlace(it.value(), secrets);
            }
        }
    } else if (j.is_array()) {
        for (auto& elem : j) {
            maskInPlace(elem, secrets);
        }
    }
}

inline SecretSet buildKeySet(std::span<const std::string_view> keys) {
    SecretSet out;
    out.reserve(keys.size());
    // Stored as-is; lookup is case-insensitive via CiHash/CiEq.
    for (auto k : keys) {
        out.emplace(std::string{ k });
    }
    return out;
}

} // namespace detail

/// @brief Pretty-print a JSON document using the given FormatOptions.
/// No redaction — use when you know the content is safe to log verbatim.
[[nodiscard]] inline std::string dump(const Json& j, const FormatOptions& fmt = {}) {
    return j.dump(fmt.indent, fmt.indentChar, fmt.ensureAscii);
}

/// @brief Pretty-print a JSON document with specified keys replaced by "***".
///
/// Matching is by key name (not JSON Pointer) at any depth. Case-insensitive.
/// Typical use: dumping a config section to the startup log while hiding
/// passwords, tokens, api_keys.
///
/// If a secret key's value is an object or array (e.g. a whole
/// `credentials` section), the entire subtree collapses to `"***"`.
/// `null` values are preserved as `null` — masking does not invent data.
[[nodiscard]] inline std::string
dumpMasked(const Json& j, std::span<const std::string_view> secretKeys, const FormatOptions& fmt = {}) {
    const auto secrets = detail::buildKeySet(secretKeys);
    Json copy = j;
    detail::maskInPlace(copy, secrets);
    return dump(copy, fmt);
}

/// @brief Convenience overload for inline key lists + FormatOptions.
[[nodiscard]] inline std::string
dumpMasked(const Json& j, std::initializer_list<std::string_view> secretKeys, const FormatOptions& fmt = {}) {
    std::vector<std::string_view> buf(secretKeys.begin(), secretKeys.end());
    return dumpMasked(j, std::span<const std::string_view>{ buf }, fmt);
}

} // namespace evolvejson
