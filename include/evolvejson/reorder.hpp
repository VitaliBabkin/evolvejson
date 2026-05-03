#pragma once

/// @file reorder.hpp
/// @brief Standalone helper to enforce canonical key order on any JSON object.
///
/// `ConfigFile::setSectionOrder(path, keys)` handles the common case where the
/// target object sits at a known JSON pointer. For array elements — where the
/// path would need a wildcard (`DataConnections/*/...`) — callers iterate
/// manually and call this free function per element.
///
/// Semantics match the `Keep` policy of `ConfigFile`: keys in `keys` come
/// first in the given order, anything else is preserved in its original
/// relative order after them. No allowlist, no callback, no rewrite trigger —
/// this is a pure document transform.

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace evolvejson {

using Json = nlohmann::ordered_json;

/// Reorder keys of `obj` so that the ones in `keys` come first in the
/// given order, followed by any remaining keys in their original relative
/// order. Returns `true` iff the resulting layout differs from the input.
///
/// No-op when `obj` is not an object (returns `false`).
inline bool reorderKeys(Json& obj, std::span<const std::string_view> keys) {
    if (!obj.is_object()) {
        return false;
    }

    // Canonical layout holds iff listed keys appear in order and every
    // unknown key sits after all listed keys already seen. A single pass
    // decides whether rebuild is needed.
    bool listedOutOfOrder = false;
    bool listedAfterUnknown = false;
    bool sawUnknown = false;
    std::size_t expectedIdx = 0;

    for (const auto& [k, _] : obj.items()) {
        auto listedIt = std::find(keys.begin(), keys.end(), k);
        if (listedIt == keys.end()) {
            sawUnknown = true;
            continue;
        }
        if (sawUnknown) {
            listedAfterUnknown = true;
        }
        const std::size_t pos = static_cast<std::size_t>(std::distance(keys.begin(), listedIt));
        if (pos < expectedIdx) {
            listedOutOfOrder = true;
        }
        expectedIdx = pos + 1;
    }

    if (!listedOutOfOrder && !listedAfterUnknown) {
        return false;
    }

    Json rebuilt = Json::object();
    for (const auto& k : keys) {
        auto it = obj.find(std::string{ k });
        if (it != obj.end()) {
            rebuilt[std::string{ k }] = std::move(*it);
        }
    }
    for (auto& [k, v] : obj.items()) {
        if (!rebuilt.contains(k)) {
            rebuilt[k] = std::move(v);
        }
    }
    obj = std::move(rebuilt);
    return true;
}

/// Convenience overload: accept any contiguous range of strings by
/// converting to a `std::string_view` span. Common call sites pass
/// `std::array<std::string_view, N>` or `std::vector<std::string_view>`
/// directly through the primary overload; this one covers
/// `std::vector<std::string>` and similar owning containers.
template <typename Container>
    requires requires(const Container& c) {
        std::size(c);
        { *std::begin(c) } -> std::convertible_to<std::string_view>;
    }
inline bool reorderKeys(Json& obj, const Container& keys) {
    std::vector<std::string_view> views;
    views.reserve(std::size(keys));
    for (const auto& k : keys) {
        views.emplace_back(k);
    }
    return reorderKeys(obj, std::span<const std::string_view>{ views });
}

} // namespace evolvejson
