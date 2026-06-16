#pragma once

#include <algorithm>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "backup.hpp"
#include "format.hpp"
#include "masking.hpp"
#include "migration.hpp"

namespace evolvejson {

using Json = nlohmann::ordered_json;

/// @brief Policy for keys that appear in the document but are not declared
/// in any `ConfigFile::setSectionSchema(path, ...)` rule for their parent
/// object. Only objects that have a registered schema rule are subject to
/// this policy — objects without a schema rule are untouched. Order rules
/// (`setSectionOrder`) do NOT participate in this check; they are purely
/// cosmetic.
enum class UnknownKeyPolicy {
    /// Preserve unknown keys untouched. No diagnostic is produced.
    /// Pick this when you don't care about strictness.
    Keep,

    /// Remove unknown keys from the document and trigger a rewrite. Use
    /// this for strict configs where typos should not persist on disk.
    Drop,

    /// Preserve unknown keys but invoke `onUnknownKey(path, key)` for each
    /// one. If no callback is registered, Warn is a silent no-op — i.e.
    /// indistinguishable from Keep. This is the default: safe by
    /// construction, but surfaces typos when the user opts in by
    /// registering a callback.
    Warn,
};

/// @brief Load-time behaviour knobs.
struct LoadOptions {
    /// JSON key that stores the schema version. Defaults to "Version".
    std::string versionKey{ "Version" };

    /// Directory for `.bak` snapshots. Empty = same dir as the config file.
    std::filesystem::path backupDir{};

    /// How many `.bak` snapshots to keep. 0 = keep all (default — no data loss).
    std::size_t keepBackups{ 0 };

    /// If true, load() re-saves the file when it had to mutate the raw
    /// document (for example: insert a missing version key, apply
    /// migrations, or reorder keys). If false, the caller must call
    /// save() explicitly.
    bool autoRewriteOnChange{ true };

    /// If true, takes a `.bak` snapshot before running migrations.
    bool backupBeforeMigration{ true };

    /// If true, `save()` takes a `.bak` snapshot on every call (when the
    /// target file already exists). Set to `false` for workflows that
    /// call `save()` repeatedly — e.g. runtime config edits or
    /// encrypt-on-save loops — where accumulating `.bak` files per call
    /// is undesirable. Default `true` preserves conservative behaviour.
    bool backupOnSave{ true };

    /// If the file has no versionKey at all, treat it as this version.
    /// Typical use: existing legacy configs written before versioning was added.
    /// The missing versionKey is then inserted into the document and written
    /// back (triggering a rewrite). After that, normal migrations run as usual.
    uint32_t assumedLegacyVersion{ 0 };

    /// Formatting applied when the file is (re-)written, and used by
    /// `ConfigFile::dumpDocument()` / `dumpSection()` by default.
    FormatOptions format{};

    /// Default list of case-insensitive key names treated as secrets by
    /// `ConfigFile::dumpDocument()` and `dumpSection()`. Replaced with
    /// "***" in any output these methods produce. Free functions in
    /// `masking.hpp` remain unaffected — they take explicit key lists.
    std::vector<std::string> secretKeys{
        "password", "token", "apikey", "api_key", "secret",
    };

    /// How to treat keys found in objects that have a registered
    /// `setSectionSchema` rule but are not in the rule's known-keys set.
    /// Default is Warn, which is a silent no-op unless the user
    /// registers `ConfigFile::onUnknownKey`. See @ref UnknownKeyPolicy.
    UnknownKeyPolicy unknownKeys{ UnknownKeyPolicy::Warn };
};

/// @brief Outcome of a successful load.
struct LoadResult {
    Json json;                  ///< the fully-migrated raw document
    uint32_t loadedVersion{};   ///< schema version found on disk before migration
    uint32_t finalVersion{};    ///< schema version after migrations (== target)
    bool wasMigrated{ false };  ///< true if any migration was applied
    bool wasRewritten{ false }; ///< true if file was re-saved (defaults or migration)
};

/// @brief Versioned JSON config loader with migration pipeline.
class ConfigFile {
public:
    using AfterLoadCallback = std::function<void(const Json&)>;
    using BeforeSaveCallback = std::function<void(Json&)>;
    using ErrorCallback = std::function<void(std::string_view error)>;
    using UnknownKeyCallback = std::function<void(std::string_view path, std::string_view key)>;

    ConfigFile(std::filesystem::path path, uint32_t targetVersion, LoadOptions opts = {})
        : m_path(std::move(path)),
          m_targetVersion(targetVersion),
          m_opts(std::move(opts)) {}

    ConfigFile& addMigration(Migration m) {
        m_migrations.push_back(std::move(m));
        return *this;
    }

    ConfigFile& addMigration(uint32_t from, uint32_t to, std::string description, std::function<void(Json&)> apply) {
        m_migrations.push_back(Migration{ from, to, std::move(description), std::move(apply) });
        return *this;
    }

    ConfigFile& onAfterLoad(AfterLoadCallback cb) {
        m_afterLoad = std::move(cb);
        return *this;
    }

    /// Register a callback invoked inside every `save()` just before the
    /// document is serialised. The callback mutates a **copy** of the
    /// document that is then written to disk — the caller's in-memory
    /// value (and the document cached by `document()`) stays untouched.
    ///
    /// Canonical use case: encrypt-on-save / decrypt-on-load workflows.
    /// The in-memory doc holds plaintext passwords; this callback encrypts
    /// them on the way to disk. No `onAfterLoad` mutation is needed:
    /// callers decrypt on their own after `load()` returns.
    ///
    /// Throwing from the callback turns the `save()` into an error — the
    /// file is not overwritten. The existing file on disk is therefore
    /// unchanged; any `.bak` snapshot taken at the start of `save()`
    /// remains as-is.
    ConfigFile& onBeforeSave(BeforeSaveCallback cb) {
        m_beforeSave = std::move(cb);
        return *this;
    }

    /// Register a callback invoked once per key found in the loaded
    /// document that is NOT in the known-keys set declared by a
    /// `setSectionSchema` rule, when `LoadOptions::unknownKeys` is `Warn`
    /// or `Drop`. `path` is the JSON Pointer-style path of the *parent*
    /// object (the one that has the schema rule) — empty string for root.
    /// `key` is the offending key's name.
    ///
    /// Timing asymmetry:
    ///   - Under `Warn`, the callback fires during the schema check, i.e.
    ///     on **every** `load()` that finds the offending key — whether or
    ///     not the document needs a rewrite. Matches the "tell me every
    ///     time you see a typo" mental model.
    ///   - Under `Drop`, the callback fires **immediately after** the key
    ///     is removed from the document, on every load that actually drops
    ///     it. Matches the "tell me when you drop something" audit-log
    ///     mental model.
    ///   - Under `Keep`, the callback is never invoked.
    ///
    /// Order rules (`setSectionOrder`) never trigger this callback — they
    /// are purely cosmetic and do not act as schema allowlists.
    ///
    /// Throwing from the callback is swallowed — these are diagnostics,
    /// not control flow.
    ConfigFile& onUnknownKey(UnknownKeyCallback cb) {
        m_onUnknownKey = std::move(cb);
        return *this;
    }

    /// @name Key order enforcement
    ///
    /// Apply a canonical key order to a specific object inside the document.
    /// Keys in `keys` are moved to the front in the given order; any other
    /// keys are preserved in their original relative order after them.
    ///
    /// `path` is a JSON Pointer-style string (see @ref section). Leading `/`
    /// is optional. Empty string or `/` targets the document root.
    ///
    /// **Wildcards.** A single segment `*` expands to "every element of an
    /// array" or "every value of an object" at that point. The rule is then
    /// applied to each child independently (and recursively to deeper
    /// segments). Examples:
    ///
    ///   `"DataConnections/*"`                    — every connector entry
    ///   `"DataConnections/*/virtualServers/*"`   — every nested VS entry
    ///   `"sections/*/items/*"`                   — both levels of nesting
    ///
    /// Rules are applied during `load()` after migrations, in registration
    /// order. If reordering actually changes the document, the rewrite
    /// trigger fires.
    ///
    /// **This API is purely cosmetic.** It only reshapes the document layout —
    /// it does NOT validate the set of keys present. For schema validation
    /// (warn/drop on keys not declared by your DTO), use @ref setSectionSchema.
    /// @{
    ConfigFile& setSectionOrder(std::vector<std::string> keys) {
        m_orderRules.push_back({ {}, std::move(keys) });
        return *this;
    }

    ConfigFile& setSectionOrder(std::string path, std::vector<std::string> keys) {
        m_orderRules.push_back({ std::move(path), std::move(keys) });
        return *this;
    }

    /// Same as `setSectionOrder(path, keys)` but derives the canonical key
    /// list from a C++ struct: serialises a default-constructed `T` via
    /// nlohmann's `to_json` (provided by
    /// `NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT`) and uses the
    /// resulting top-level keys, in declaration order. Single source of
    /// truth — when the struct grows a field, the order follows.
    template <typename T>
    ConfigFile& setSectionOrder(std::string path) {
        m_orderRules.push_back({ std::move(path), keysOf<T>() });
        return *this;
    }

    /// @}

    /// @name Schema validation
    ///
    /// Declare the set of keys that are part of the schema for an object at
    /// `path`. Anything in the loaded document that is NOT in this set is
    /// considered an unknown key, and is handled per
    /// @ref LoadOptions::unknownKeys (Keep / Warn / Drop) — invoking
    /// `onUnknownKey(path, key)` if a callback is registered.
    ///
    /// Schema is independent from key order. A typical setup pairs both:
    /// ```cpp
    /// cfg.setSectionOrder<ServerSection> ("server");
    /// cfg.setSectionSchema<ServerSection>("server");
    /// ```
    /// — call the two methods explicitly when both apply; they are deliberately
    /// kept separate because the two concerns (cosmetic layout, schema policing)
    /// are independent.
    ///
    /// Two ways to declare the schema:
    ///
    ///   - **From a C++ struct** — the templated overload serialises a
    ///     default-constructed `T` to JSON and uses the resulting top-level
    ///     keys as the allowed set.
    ///
    ///   - **Explicit list** — pass the allowed keys directly. Useful when
    ///     the section's shape is not modelled by a single C++ DTO.
    ///
    /// Wildcards in `path` work the same as in `setSectionOrder`. Rules with
    /// no matching path are silently skipped. Schema rules run after order
    /// rules, so `Drop` removals can affect the final layout.
    /// @{
    template <typename T>
    ConfigFile& setSectionSchema(std::string path) {
        m_schemaRules.push_back({ std::move(path), keysOf<T>() });
        return *this;
    }

    ConfigFile& setSectionSchema(std::string path, std::vector<std::string> keys) {
        m_schemaRules.push_back({ std::move(path), std::move(keys) });
        return *this;
    }

    /// Root-level schema (mirrors the no-path `setSectionOrder` overload).
    /// Equivalent to `setSectionSchema("", keys)` but reads cleaner at the
    /// call site — `cfg.setSectionSchema({"a","b"})` instead of
    /// `cfg.setSectionSchema({}, {"a","b"})` which is visually noisy.
    ConfigFile& setSectionSchema(std::vector<std::string> keys) {
        m_schemaRules.push_back({ {}, std::move(keys) });
        return *this;
    }

    /// @}

    /// @name Load variants
    /// @{

    /// Primary form — load + migrate + (optionally) rewrite.
    /// Never throws. On failure returns an error string.
    [[nodiscard]] std::expected<LoadResult, std::string> load() {
        namespace fs = std::filesystem;
        std::error_code ec;

        // Reject malformed migration lists upfront — duplicate fromVersion
        // (historically "first-wins UB") and non-progressing toVersion
        // (would infinite-loop the apply phase).
        if (auto problem = validateMigrations()) {
            return std::unexpected(std::move(*problem));
        }

        if (!fs::exists(m_path, ec)) {
            return std::unexpected(std::format("Config file not found: {}", m_path.string()));
        }

        Json doc;
        try {
            std::ifstream in(m_path);
            if (!in) {
                return std::unexpected(std::format("Cannot open config file: {}", m_path.string()));
            }
            in >> doc;
        } catch (const std::exception& e) {
            return std::unexpected(std::format("JSON parse error in {}: {}", m_path.string(), e.what()));
        }

        LoadResult res;

        // Detect version. Three cases:
        //   - missing entirely: insert assumedLegacyVersion (legacy path).
        //   - present and a valid non-negative integer that fits uint32_t:
        //     use it.
        //   - present but malformed (string, float, negative, overflow):
        //     fail loudly. Silently overwriting a typo would destroy the
        //     user's intent and hide a real problem.
        uint32_t current = 0;
        if (!doc.contains(m_opts.versionKey)) {
            current = m_opts.assumedLegacyVersion;
            doc[m_opts.versionKey] = current;
            res.wasRewritten = true;
        } else {
            const auto& vnode = doc[m_opts.versionKey];
            if (!vnode.is_number_integer()) {
                return std::unexpected(std::format("Invalid '{}' field in {}: expected unsigned integer, got {}",
                                                   m_opts.versionKey,
                                                   m_path.string(),
                                                   vnode.type_name()));
            }
            // Reject negatives explicitly — nlohmann's get<uint32_t>() on a
            // negative number wraps around silently.
            if (!vnode.is_number_unsigned()) {
                return std::unexpected(
                    std::format("Invalid '{}' field in {}: must be non-negative", m_opts.versionKey, m_path.string()));
            }
            const auto raw = vnode.get<uint64_t>();
            if (raw > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
                return std::unexpected(std::format("Invalid '{}' field in {}: value {} exceeds uint32_t range",
                                                   m_opts.versionKey,
                                                   m_path.string(),
                                                   raw));
            }
            current = static_cast<uint32_t>(raw);
        }
        res.loadedVersion = current;

        // Apply migration chain.
        if (current != m_targetVersion) {
            if (m_opts.backupBeforeMigration) {
                Backup backup(m_opts.backupDir, m_opts.keepBackups);
                (void) backup.snapshot(m_path, current);
            }

            while (current != m_targetVersion) {
                auto it = std::find_if(m_migrations.begin(), m_migrations.end(), [current](const Migration& m) {
                    return m.fromVersion == current;
                });
                if (it == m_migrations.end()) {
                    return std::unexpected(
                        std::format("No migration path from version {} towards {}", current, m_targetVersion));
                }

                try {
                    if (it->apply) {
                        it->apply(doc);
                    }
                } catch (const std::exception& e) {
                    return std::unexpected(std::format("Migration {}->{} ('{}') failed: {}",
                                                       it->fromVersion,
                                                       it->toVersion,
                                                       it->description,
                                                       e.what()));
                }

                current = it->toVersion;
                doc[m_opts.versionKey] = current;
                res.wasMigrated = true;
                res.wasRewritten = true;
            }
        }
        res.finalVersion = current;

        // Apply any registered key-ordering rules. Post-migration is the
        // right spot: migrations may introduce new sections, and the user's
        // canonical order applies to the final shape.
        if (applyOrderRules(doc)) {
            res.wasRewritten = true;
        }

        // Apply schema rules — fires onUnknownKey for keys not declared by a
        // setSectionSchema rule, and (under Drop) removes them. Runs after
        // order rules so the diagnostic path matches the final layout.
        if (applySchemaRules(doc)) {
            res.wasRewritten = true;
        }

        // Persist if something changed.
        // backupBeforeMigration already snapshotted the pre-migration file, so
        // the internal save skips backupOnSave to avoid a second (redundant and
        // misleadingly-named) backup of the same on-disk content.
        if (res.wasRewritten && m_opts.autoRewriteOnChange) {
            auto saveRes = saveImpl(doc, /*takeBackup=*/false);
            if (!saveRes) {
                return std::unexpected(saveRes.error());
            }
        }

        // Store the loaded document; section<T>() and document() read from it.
        m_document = std::make_unique<Json>(doc);

        if (m_afterLoad) {
            try {
                m_afterLoad(*m_document);
            } catch (...) {
                // Callback exceptions are intentionally swallowed — diagnostics, not control flow.
            }
        }

        res.json = doc;
        return res;
    }

    /// Convenience form — fills `out` and returns bool. On failure invokes
    /// `onError` (if provided) with the error message. Never throws.
    bool load(LoadResult& out, const ErrorCallback& onError = {}) noexcept {
        try {
            auto r = load();
            if (!r) {
                if (onError) {
                    onError(r.error());
                }
                return false;
            }
            out = std::move(*r);
            return true;
        } catch (const std::exception& e) {
            if (onError) {
                onError(e.what());
            }
            return false;
        } catch (...) {
            if (onError) {
                onError("Unknown exception in ConfigFile::load()");
            }
            return false;
        }
    }

    /// @}

    /// Save a document back to disk. Takes a backup first if the file exists.
    ///
    /// If an `onBeforeSave` hook is registered, it runs against a private
    /// copy of `j` — the caller's value is never mutated. The copy is then
    /// what gets serialised. This makes encrypt-on-save semantics trivial:
    /// in memory = plaintext, on disk = ciphertext.
    ///
    /// **Skip-if-identical:** before doing any disk work, the would-be bytes
    /// (post-hook, post-format) are compared against the current on-disk
    /// bytes. If they match, `save()` is a complete no-op — no `.bak`, no
    /// `.tmp`, no rename. This lets `autoRewriteOnChange` callers stay
    /// idempotent: a steady-state config produces no churn even when
    /// `applyOrderRules` flagged a logical "change" that turned out to
    /// serialise to the same bytes.
    [[nodiscard]] std::expected<void, std::string> save(const Json& j) const {
        return saveImpl(j, m_opts.backupOnSave);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return m_path;
    }

    [[nodiscard]] uint32_t targetVersion() const noexcept {
        return m_targetVersion;
    }

    /// @name Typed section access — call after load()
    ///
    /// Path is a JSON Pointer-style key with '/' as separator, e.g.:
    ///   "CoverageConnection"                  — top-level object
    ///   "Users/Migration/SqlDbTr3"            — nested object
    ///   "Symbols/PriceFilterLevel"            — array, deserialize to std::vector<T>
    ///
    /// `T` is deserialized via nlohmann's adl_serializer; use
    /// `NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT` on your struct so that
    /// missing fields quietly fall back to C++ defaults.
    /// @{

    /// Deserialize a section by path. Returns an error if the path does not
    /// exist or the stored value cannot be converted to T.
    template <typename T> [[nodiscard]] std::expected<T, std::string> section(std::string_view path) const {
        if (!m_document) {
            return std::unexpected(std::string{ "section() called before load() succeeded" });
        }

        try {
            const auto ptr = toPointer(path);
            if (!m_document->contains(ptr)) {
                return std::unexpected(std::format("Section '{}' not found", path));
            }
            return m_document->at(ptr).get<T>();
        } catch (const Json::exception& e) {
            return std::unexpected(std::format("Section '{}': {}", path, e.what()));
        } catch (const std::exception& e) {
            return std::unexpected(std::format("Section '{}': {}", path, e.what()));
        }
    }

    /// Deserialize a section by path. If the path is missing or conversion
    /// fails, returns the provided fallback. Never throws.
    template <typename T> [[nodiscard]] T sectionOr(std::string_view path, T fallback) const noexcept {
        try {
            auto r = section<T>(path);
            return r ? std::move(*r) : std::move(fallback);
        } catch (...) {
            return fallback;
        }
    }

    /// Access the whole loaded document (read-only). Returns nullptr if
    /// load() has not been called successfully yet.
    [[nodiscard]] const Json* document() const noexcept {
        return m_document.get();
    }

    [[nodiscard]] const LoadOptions& options() const noexcept {
        return m_opts;
    }

    /// @}

    /// @name Pretty-print helpers — call after load()
    ///
    /// All of these return a ready-to-log `std::string`. By default they
    /// mask keys listed in `LoadOptions::secretKeys` and use the saved
    /// `FormatOptions`. Pass overrides to change either.
    ///
    /// For a completely unredacted dump, use `evolvejson::dump(*cfg.document())`
    /// from `masking.hpp` — the free function never masks.
    /// @{

    /// Pretty-print the whole loaded document. Masked. Empty string if
    /// load() has not run.
    [[nodiscard]] std::string dumpDocument() const {
        return dumpDocument(m_opts.format);
    }

    [[nodiscard]] std::string dumpDocument(const FormatOptions& fmt) const {
        if (!m_document) {
            return {};
        }
        return maskedDump(*m_document, fmt);
    }

    /// Pretty-print a subtree addressed by JSON Pointer-style path.
    /// Returns empty string if the path is missing or load() has not run.
    [[nodiscard]] std::string dumpSection(std::string_view path) const {
        return dumpSection(path, m_opts.format);
    }

    [[nodiscard]] std::string dumpSection(std::string_view path, const FormatOptions& fmt) const {
        if (!m_document) {
            return {};
        }
        try {
            const auto ptr = toPointer(path);
            if (!m_document->contains(ptr)) {
                return {};
            }
            return maskedDump(m_document->at(ptr), fmt);
        } catch (const std::exception&) {
            return {};
        }
    }

    /// @}

private:
    /// Implementation shared by the public save() and the internal autoRewriteOnChange path.
    /// `takeBackup` controls whether a backupOnSave snapshot is taken before writing;
    /// the internal path passes false because backupBeforeMigration already snapshotted
    /// the pre-migration file — a second snapshot of the same on-disk content would be
    /// redundant and misleadingly named (version from j ≠ version currently on disk).
    [[nodiscard]] std::expected<void, std::string> saveImpl(const Json& j, bool takeBackup) const {
        namespace fs = std::filesystem;
        std::error_code ec;

        // Give onBeforeSave a private mutable copy. This preserves the
        // "caller's Json is const" contract of save() while letting hooks
        // transform what actually lands on disk.
        const Json* toWrite = &j;
        Json staging;
        if (m_beforeSave) {
            staging = j;
            try {
                m_beforeSave(staging);
            } catch (const std::exception& e) {
                return std::unexpected(std::format("onBeforeSave threw: {}", e.what()));
            } catch (...) {
                return std::unexpected(std::string{ "onBeforeSave threw unknown exception" });
            }
            toWrite = &staging;
        }

        // Serialize once — we need the bytes both for the identical-content
        // check and (potentially) for the actual write.
        std::string serialized;
        try {
            const auto& fmt = m_opts.format;
            serialized = toWrite->dump(fmt.indent, fmt.indentChar, fmt.ensureAscii);
        } catch (const std::exception& e) {
            return std::unexpected(std::format("Save error: {}", e.what()));
        }

        // Skip-if-identical: compare against current on-disk bytes. Any IO
        // error during the read is treated as "not identical" and falls
        // through to the normal write path so we degrade safely.
        if (fs::exists(m_path, ec)) {
            try {
                std::ifstream in(m_path, std::ios::binary);
                if (in) {
                    std::string existing((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    if (existing == serialized) {
                        return {};
                    }
                }
            } catch (...) {
                // Read failed — fall through to normal save path.
            }
        }

        if (takeBackup && fs::exists(m_path, ec)) {
            Backup backup(m_opts.backupDir, m_opts.keepBackups);
            uint32_t ver = 0;
            if (j.contains(m_opts.versionKey) && j[m_opts.versionKey].is_number_integer()) {
                ver = j[m_opts.versionKey].get<uint32_t>();
            }
            (void) backup.snapshot(m_path, ver);
        }

        // Atomic write: serialise into <path>.tmp, flush, close, then
        // rename onto the target. On POSIX, rename() is atomic; on
        // Windows, fs::rename delegates to MoveFileExW with
        // MOVEFILE_REPLACE_EXISTING which is atomic from the filesystem's
        // point of view. A crash or write-failure mid-dump therefore
        // leaves the original file untouched.
        fs::path tmpPath = m_path;
        tmpPath += ".tmp";

        try {
            std::ofstream out(tmpPath, std::ios::trunc | std::ios::binary);
            if (!out) {
                return std::unexpected(std::format("Cannot write config file: {}", tmpPath.string()));
            }
            // Turn silent stream failures (badbit / failbit) into exceptions
            // so ENOSPC / quota / disk-full errors propagate instead of
            // silently producing a truncated file.
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out << serialized;
            out.flush();
            out.close();
        } catch (const std::exception& e) {
            std::error_code rmec;
            fs::remove(tmpPath, rmec);
            return std::unexpected(std::format("Save error: {}", e.what()));
        }

        std::error_code renameEc;
        fs::rename(tmpPath, m_path, renameEc);
        if (renameEc) {
            std::error_code rmec;
            fs::remove(tmpPath, rmec);
            return std::unexpected(std::format("Atomic replace failed: {} ({})", m_path.string(), renameEc.message()));
        }

        return {};
    }

    /// Call `dumpMasked` using the configured `secretKeys`. Handles the
    /// std::string → std::string_view span conversion in one place.
    [[nodiscard]] std::string maskedDump(const Json& j, const FormatOptions& fmt) const {
        std::vector<std::string_view> keyViews;
        keyViews.reserve(m_opts.secretKeys.size());
        for (const auto& k : m_opts.secretKeys) {
            keyViews.emplace_back(k);
        }
        return dumpMasked(j, std::span<const std::string_view>{ keyViews }, fmt);
    }

    struct OrderRule {
        std::string path;              // "" = root
        std::vector<std::string> keys; // desired order
    };

    struct SchemaRule {
        std::string path;                    // "" = root
        std::vector<std::string> knownKeys;  // allowed-keys set
    };

    /// Extract the top-level key list of a default-constructed `T` after
    /// JSON serialisation. Relies on `to_json(Json&, const T&)` being
    /// available for `T` (typically via
    /// `NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT`). Order matches the
    /// macro's argument order — i.e. struct field declaration order.
    /// Returns an empty vector if `T{}` does not serialise to a JSON object.
    ///
    /// `T` must be default-constructible — we need a fresh instance to ask
    /// nlohmann what keys it would write. A non-default-constructible DTO
    /// would silently produce an empty rule at runtime; the static_assert
    /// turns that into a compile-time error pointing at the call site.
    template <typename T>
    static std::vector<std::string> keysOf() {
        static_assert(std::is_default_constructible_v<T>,
            "evolvejson::ConfigFile::keysOf<T>() requires T to be default-constructible — "
            "T must have a public T() so we can derive its key list from to_json(T{}).");
        Json sample = T{};
        std::vector<std::string> keys;
        if (sample.is_object()) {
            keys.reserve(sample.size());
            for (const auto& [k, _] : sample.items()) {
                keys.push_back(k);
            }
        }
        return keys;
    }

    /// Validate the shape of the registered migration list. Rejects:
    ///  - two entries sharing the same `fromVersion` (ambiguous chain);
    ///  - any entry where `toVersion <= fromVersion` (zero or negative
    ///    progress — leads to an infinite loop in the apply phase).
    ///
    /// Returns an error message naming the offender(s) on the first
    /// problem; `std::nullopt` if every registered migration is sane.
    ///
    /// O(n²) in the number of migrations — acceptable since `n` is the
    /// number of schema versions, not data points.
    [[nodiscard]] std::optional<std::string> validateMigrations() const {
        for (std::size_t i = 0; i < m_migrations.size(); ++i) {
            const auto& m = m_migrations[i];
            if (m.toVersion <= m.fromVersion) {
                return std::format("Invalid migration '{}': toVersion ({}) must be "
                                   "strictly greater than fromVersion ({})",
                                   m.description,
                                   m.toVersion,
                                   m.fromVersion);
            }
            for (std::size_t j = i + 1; j < m_migrations.size(); ++j) {
                if (m_migrations[i].fromVersion == m_migrations[j].fromVersion) {
                    return std::format("Duplicate migration fromVersion={}: '{}' and '{}' "
                                       "both claim to apply starting from that version",
                                       m_migrations[i].fromVersion,
                                       m_migrations[i].description,
                                       m_migrations[j].description);
                }
            }
        }
        return std::nullopt;
    }

    /// Convert "a/b/c" → json_pointer "/a/b/c". Leading '/' is allowed.
    static Json::json_pointer toPointer(std::string_view path) {
        std::string p;
        p.reserve(path.size() + 1);
        if (path.empty() || path.front() != '/') {
            p.push_back('/');
        }
        p.append(path);
        return Json::json_pointer(p);
    }

    /// Reorder keys of `obj` so that the ones in `keys` come first in the
    /// given order and any other keys are preserved in their original
    /// relative order after them. Pure cosmetic transform — no schema
    /// validation, no callback. For schema enforcement see
    /// @ref applySchemaRuleAt.
    ///
    /// Returns true iff the resulting layout differs from the input — and
    /// therefore a rewrite is needed.
    static bool reorderKeys(Json& obj, const std::vector<std::string>& keys) {
        if (!obj.is_object()) {
            return false;
        }

        // Canonical layout holds iff listed keys appear in declared order
        // AND every unknown key sits after all listed keys already seen.
        // A single pass decides whether rebuild is needed.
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
            auto it = obj.find(k);
            if (it != obj.end()) {
                rebuilt[k] = std::move(*it);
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

    /// Apply a single schema rule to `obj`: under `Warn`, fire the callback
    /// for every key not in `known`; under `Drop`, remove the key from `obj`
    /// (and fire the callback after removal, audit-log style); under `Keep`,
    /// no diagnostic and no removal.
    ///
    /// `path` is the concrete (non-wildcard) JSON Pointer-style path of the
    /// object — used only for diagnostics.
    ///
    /// Returns true iff the document was mutated (Drop removed a key) and
    /// therefore needs a rewrite.
    static bool applySchemaRuleAt(Json& obj,
                                  const std::vector<std::string>& known,
                                  UnknownKeyPolicy policy,
                                  std::string_view path,
                                  const UnknownKeyCallback& onUnknown) {
        if (!obj.is_object() || policy == UnknownKeyPolicy::Keep) {
            return false;
        }

        // O(n+m) lookup via small unordered_set.
        std::unordered_set<std::string> set;
        set.reserve(known.size());
        for (const auto& k : known) set.insert(k);

        if (policy == UnknownKeyPolicy::Warn) {
            if (!onUnknown) return false;  // silent without a callback
            for (const auto& [k, _] : obj.items()) {
                if (!set.contains(k)) {
                    try { onUnknown(path, k); } catch (...) {}
                }
            }
            return false;  // Warn never mutates the document
        }

        // policy == Drop
        std::vector<std::string> victims;
        for (const auto& [k, _] : obj.items()) {
            if (!set.contains(k)) victims.push_back(k);
        }
        if (victims.empty()) return false;

        for (const auto& k : victims) {
            obj.erase(k);
            if (onUnknown) {
                try { onUnknown(path, k); } catch (...) {}
            }
        }
        return true;
    }

    /// Split a JSON Pointer-style path into its segments. Leading '/' and
    /// the empty / "/" cases yield an empty vector (root). Wildcards `*`
    /// are returned as-is — the walker interprets them.
    static std::vector<std::string> splitPath(std::string_view path) {
        std::vector<std::string> segs;
        if (path.empty() || path == "/") {
            return segs;
        }
        std::size_t start = (path.front() == '/') ? 1u : 0u;
        while (start <= path.size()) {
            const auto end = path.find('/', start);
            if (end == std::string_view::npos) {
                segs.emplace_back(path.substr(start));
                break;
            }
            segs.emplace_back(path.substr(start, end - start));
            start = end + 1;
        }
        return segs;
    }

    /// Generic path walker. When a `*` segment is hit, recurse into every
    /// array element (or object value) at that point. When `segs` runs out,
    /// invoke `leaf(node, currentPath)` against the reached node.
    /// `currentPath` is the concrete path to `node` for diagnostics.
    template <typename Leaf>
    static void walkPath(Json& node,
                         std::span<const std::string> segs,
                         std::string& currentPath,
                         Leaf&& leaf) {
        if (segs.empty()) {
            leaf(node, currentPath);
            return;
        }

        const std::string& seg = segs.front();
        const auto rest = segs.subspan(1);

        if (seg == "*") {
            // Iterate every child. Arrays index by position, objects by key.
            if (node.is_array()) {
                std::size_t i = 0;
                for (auto& el : node) {
                    const std::size_t saved = currentPath.size();
                    if (!currentPath.empty()) currentPath.push_back('/');
                    currentPath += std::to_string(i);
                    walkPath(el, rest, currentPath, leaf);
                    currentPath.resize(saved);
                    ++i;
                }
            } else if (node.is_object()) {
                for (auto& [k, v] : node.items()) {
                    const std::size_t saved = currentPath.size();
                    if (!currentPath.empty()) currentPath.push_back('/');
                    currentPath += k;
                    walkPath(v, rest, currentPath, leaf);
                    currentPath.resize(saved);
                }
            }
            return;
        }

        // Plain segment — descend into a named child of an object.
        if (!node.is_object()) return;
        auto it = node.find(seg);
        if (it == node.end()) return;
        const std::size_t saved = currentPath.size();
        if (!currentPath.empty()) currentPath.push_back('/');
        currentPath += seg;
        walkPath(*it, rest, currentPath, leaf);
        currentPath.resize(saved);
    }

    /// Apply every registered order rule. Returns true if any rule changed
    /// the document layout.
    bool applyOrderRules(Json& doc) const {
        bool changed = false;
        for (const auto& rule : m_orderRules) {
            const auto segs = splitPath(rule.path);
            std::string currentPath;
            walkPath(doc, std::span<const std::string>(segs), currentPath,
                [&](Json& node, std::string_view /*path*/) {
                    if (reorderKeys(node, rule.keys)) changed = true;
                });
        }
        return changed;
    }

    /// Apply every registered schema rule. Returns true if any rule mutated
    /// the document (only Drop policy can mutate; Warn is read-only).
    bool applySchemaRules(Json& doc) const {
        bool changed = false;
        for (const auto& rule : m_schemaRules) {
            const auto segs = splitPath(rule.path);
            std::string currentPath;
            walkPath(doc, std::span<const std::string>(segs), currentPath,
                [&](Json& node, std::string_view path) {
                    if (applySchemaRuleAt(node, rule.knownKeys,
                                          m_opts.unknownKeys, path, m_onUnknownKey))
                    {
                        changed = true;
                    }
                });
        }
        return changed;
    }

    std::filesystem::path m_path;
    uint32_t m_targetVersion;
    LoadOptions m_opts;
    std::vector<Migration> m_migrations;
    AfterLoadCallback m_afterLoad;
    BeforeSaveCallback m_beforeSave;
    UnknownKeyCallback m_onUnknownKey;
    std::unique_ptr<Json> m_document; // populated by load()
    std::vector<OrderRule> m_orderRules;
    std::vector<SchemaRule> m_schemaRules;
};

} // namespace evolvejson
