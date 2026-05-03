#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

namespace evolvejson {

using Json = nlohmann::ordered_json;

/// @brief One schema-version step, applied to the raw JSON document.
///
/// Migrations are pure JSON transformations: they do not depend on the
/// typed C++ structs of the current code, so old struct definitions do
/// not need to be kept around after bumping the schema version.
///
/// Apply is expected to be:
///   - pure w.r.t. the passed json (no I/O, no globals);
///   - idempotent if re-applied to already-migrated input (defensive);
///   - noexcept-ish — throw only on truly corrupt input. The caller
///     catches and reports with description.
struct Migration {
    /// Schema version that this migration expects on input.
    uint32_t fromVersion{ 0 };

    /// Schema version produced on output. Must be strictly greater than fromVersion.
    uint32_t toVersion{ 0 };

    /// Human description, written to log on apply. Required (empty = warning).
    std::string description;

    /// JSON transformation. Receives the whole document, mutates it in place.
    std::function<void(Json&)> apply;
};

} // namespace evolvejson
