#pragma once

/// @file evolvejson.hpp
/// @brief Umbrella header — the recommended entry point for evolvejson.
///
/// Pulls in every public header in the library. Use this when you want
/// `ConfigFile`, `dumpMasked`, `reorderKeys`, and friends all at once:
///
/// ```cpp
/// #include <evolvejson/evolvejson.hpp>
///
/// evolvejson::ConfigFile cfg{ path, 1 };
/// // ...
/// ```
///
/// Per-feature headers (`config.hpp`, `masking.hpp`, `reorder.hpp`,
/// `backup.hpp`, `format.hpp`, `migration.hpp`) remain available for
/// callers who prefer to include only what they use.

#include "backup.hpp"
#include "config.hpp"
#include "format.hpp"
#include "masking.hpp"
#include "migration.hpp"
#include "reorder.hpp"
