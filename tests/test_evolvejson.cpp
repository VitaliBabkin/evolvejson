#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include <nlohmann/json.hpp>

#include "evolvejson/config.hpp"
#include "evolvejson/masking.hpp"
#include "evolvejson/backup.hpp"
#include "evolvejson/reorder.hpp"

namespace fs = std::filesystem;
using evolvejson::ConfigFile;
using evolvejson::LoadOptions;
using evolvejson::LoadResult;
using evolvejson::Migration;
using evolvejson::Json;

namespace {

struct ScopedTempDir {
    fs::path path;

    ScopedTempDir() {
        static std::atomic<uint64_t> counter{ 0 };
        auto base = fs::temp_directory_path() / "evolvejson_tests";
        fs::create_directories(base);
        const auto ts =
            std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0;; ++i) {
            auto candidate = base / ("t_" + std::to_string(ts)
                                     + "_" + std::to_string(counter++)
                                     + "_" + std::to_string(i));
            std::error_code ec;
            if (fs::create_directory(candidate, ec)) {
                path = candidate;
                return;
            }
        }
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    fs::path file(std::string_view name) const { return path / name; }
};

void writeFile(const fs::path& p, std::string_view content) {
    std::ofstream out(p, std::ios::trunc | std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
    return s;
}

struct CoverageConnection {
    std::string login;
    std::string password;
    std::string server;
    bool viewOnly{ false };
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    CoverageConnection, login, password, server, viewOnly)

} // namespace

// ============================================================================
// Basic load
// ============================================================================

TEST(Evolvejson_Load, ReadsCurrentVersionAsIs)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 2,
        "CoverageConnection": { "login": "u", "password": "p", "server": "s", "viewOnly": true }
    })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/2 };
    auto res = cfg.load();

    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->loadedVersion, 2u);
    EXPECT_EQ(res->finalVersion, 2u);
    EXPECT_FALSE(res->wasMigrated);
    EXPECT_FALSE(res->wasRewritten);
}

TEST(Evolvejson_Load, MissingFileReturnsError)
{
    ScopedTempDir dir;
    ConfigFile cfg{ dir.file("nope.json"), 1 };
    auto res = cfg.load();

    EXPECT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("not found"), std::string::npos);
}

TEST(Evolvejson_Load, InvalidJsonReturnsError)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("broken.json");
    writeFile(cfgPath, "{ this is not json");

    ConfigFile cfg{ cfgPath, 1 };
    auto res = cfg.load();

    EXPECT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("parse error"), std::string::npos);
}

// ============================================================================
// bool load(out, onError)
// ============================================================================

TEST(Evolvejson_Load, BoolOverloadSuccess)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    LoadResult out;
    std::string capturedError;
    bool ok = cfg.load(out, [&](std::string_view e) { capturedError = e; });

    EXPECT_TRUE(ok);
    EXPECT_TRUE(capturedError.empty());
    EXPECT_EQ(out.finalVersion, 1u);
}

TEST(Evolvejson_Load, BoolOverloadReportsErrorThroughCallback)
{
    ScopedTempDir dir;
    ConfigFile cfg{ dir.file("missing.json"), 1 };

    LoadResult out;
    std::string capturedError;
    bool ok = cfg.load(out, [&](std::string_view e) { capturedError = e; });

    EXPECT_FALSE(ok);
    EXPECT_FALSE(capturedError.empty());
}

// ============================================================================
// Missing Version → auto-insert
// ============================================================================

TEST(Evolvejson_Load, InsertsVersionWhenMissing)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("legacy.json");
    writeFile(cfgPath, R"({ "CoverageConnection": { "login": "u" } })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/0 };
    auto res = cfg.load();

    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->loadedVersion, 0u);
    EXPECT_EQ(res->finalVersion, 0u);
    EXPECT_TRUE(res->wasRewritten);
    EXPECT_FALSE(res->wasMigrated);

    // Re-read: Version must now be present.
    auto rewritten = nlohmann::json::parse(readFile(cfgPath));
    ASSERT_TRUE(rewritten.contains("Version"));
    EXPECT_EQ(rewritten["Version"].get<uint32_t>(), 0u);
}

TEST(Evolvejson_Load, UsesAssumedLegacyVersionWhenProvided)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("legacy.json");
    writeFile(cfgPath, R"({ "AppCfg": { "ViewOnly": true } })");

    LoadOptions opts;
    opts.assumedLegacyVersion = 1;

    ConfigFile cfg{ cfgPath, /*targetVersion=*/1, opts };
    auto res = cfg.load();

    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->loadedVersion, 1u);
    EXPECT_EQ(res->finalVersion, 1u);
    EXPECT_TRUE(res->wasRewritten);
    EXPECT_FALSE(res->wasMigrated);
}

// ============================================================================
// Migrations
// ============================================================================

TEST(Evolvejson_Migrate, ViewOnlyMoves_AppCfgToCoverageConnection)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "AppCfg": { "ViewOnly": true, "Other": 42 },
        "CoverageConnection": { "login": "u", "password": "p", "server": "s" }
    })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/2 };
    cfg.addMigration(1, 2, "Move ViewOnly AppCfg -> CoverageConnection",
        [](Json& j) {
            if (j.contains("AppCfg") && j["AppCfg"].contains("ViewOnly")) {
                j["CoverageConnection"]["ViewOnly"] = j["AppCfg"]["ViewOnly"];
                j["AppCfg"].erase("ViewOnly");
            }
        });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();

    EXPECT_EQ(res->loadedVersion, 1u);
    EXPECT_EQ(res->finalVersion, 2u);
    EXPECT_TRUE(res->wasMigrated);
    EXPECT_TRUE(res->wasRewritten);

    // Rewritten file reflects migration.
    auto on_disk = nlohmann::json::parse(readFile(cfgPath));
    EXPECT_EQ(on_disk["Version"].get<uint32_t>(), 2u);
    EXPECT_TRUE(on_disk["CoverageConnection"]["ViewOnly"].get<bool>());
    EXPECT_FALSE(on_disk["AppCfg"].contains("ViewOnly"));
    EXPECT_EQ(on_disk["AppCfg"]["Other"].get<int>(), 42);
}

TEST(Evolvejson_Migrate, ChainsMultipleVersions)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "n": 1 })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/3 };
    cfg.addMigration(1, 2, "+1", [](Json& j) { j["n"] = j["n"].get<int>() + 1; });
    cfg.addMigration(2, 3, "+1", [](Json& j) { j["n"] = j["n"].get<int>() + 1; });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->finalVersion, 3u);
    EXPECT_EQ(res->json["n"].get<int>(), 3);
}

TEST(Evolvejson_Migrate, MissingMigrationReturnsError)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/3 };
    cfg.addMigration(1, 2, "ok", [](Json&) {});
    // no 2 -> 3

    auto res = cfg.load();
    EXPECT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("No migration path"), std::string::npos);
}

TEST(Evolvejson_Migrate, MigrationLambdaExceptionReportedCleanly)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/2 };
    cfg.addMigration(1, 2, "boom", [](Json&) {
        throw std::runtime_error("intentional");
    });

    auto res = cfg.load();
    EXPECT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("intentional"), std::string::npos);
    EXPECT_NE(res.error().find("boom"), std::string::npos);
}

// ============================================================================
// Backup
// ============================================================================

TEST(Evolvejson_Backup, SnapshotCreatedBeforeMigration)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "keep": "me" })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/2 };
    cfg.addMigration(1, 2, "bump", [](Json& j) { j["new"] = true; });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();

    // Find a backup file for v1.
    std::vector<fs::path> backups;
    for (const auto& e : fs::directory_iterator(dir.path)) {
        auto name = e.path().filename().string();
        if (name.find(".v1.bak") != std::string::npos) {
            backups.push_back(e.path());
        }
    }
    ASSERT_EQ(backups.size(), 1u);

    auto backupContent = nlohmann::json::parse(readFile(backups.front()));
    EXPECT_EQ(backupContent["Version"].get<uint32_t>(), 1u);
    EXPECT_EQ(backupContent["keep"].get<std::string>(), "me");
    EXPECT_FALSE(backupContent.contains("new"));
}

// Regression: during migration + autoRewriteOnChange, only ONE backup should
// be created (from backupBeforeMigration). The internal save() must NOT take
// a second, spuriously-named backup of the same pre-migration file.
TEST(Evolvejson_Backup, NoSpuriousBackupFromAutoRewriteAfterMigration)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "x": 1 })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/2 };
    cfg.addMigration(1, 2, "bump", [](Json& j) { j["x"] = 2; });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();

    // Count ALL .bak files in the directory — must be exactly 1.
    int bakCount = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) {
        if (e.path().filename().string().find(".bak") != std::string::npos) {
            ++bakCount;
        }
    }
    EXPECT_EQ(bakCount, 1) << "Expected exactly one pre-migration backup; "
                              "a second spurious backup from autoRewriteOnChange was created";
}

TEST(Evolvejson_Backup, SuffixAppendedWhenSameVersionAlreadyBackedUp)
{
    ScopedTempDir dir;
    const auto src = dir.file("config.json");
    writeFile(src, "{}");

    evolvejson::Backup backup{ dir.path, /*keepLast=*/0 };
    auto a = backup.snapshot(src, 5);
    auto b = backup.snapshot(src, 5);

    ASSERT_FALSE(a.empty());
    ASSERT_FALSE(b.empty());
    EXPECT_NE(a, b);
    EXPECT_TRUE(fs::exists(a));
    EXPECT_TRUE(fs::exists(b));
}

TEST(Evolvejson_Backup, KeepLastPrunesOlderSnapshots)
{
    ScopedTempDir dir;
    const auto src = dir.file("config.json");
    writeFile(src, "{}");

    evolvejson::Backup backup{ dir.path, /*keepLast=*/2 };
    for (uint32_t v = 1; v <= 5; ++v) {
        writeFile(src, std::string{ "{\"Version\":" } + std::to_string(v) + "}");
        (void)backup.snapshot(src, v);
    }

    std::size_t count = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) {
        if (e.path().filename().string().find(".bak") != std::string::npos) {
            ++count;
        }
    }
    EXPECT_EQ(count, 2u);
}

// ============================================================================
// Section<T>
// ============================================================================

TEST(Evolvejson_Section, DeserializesTopLevelObject)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "CoverageConnection": { "login": "u", "password": "p", "server": "s", "viewOnly": true }
    })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    auto cov = cfg.section<CoverageConnection>("CoverageConnection");
    ASSERT_TRUE(cov.has_value()) << cov.error();
    EXPECT_EQ(cov->login, "u");
    EXPECT_EQ(cov->password, "p");
    EXPECT_EQ(cov->server, "s");
    EXPECT_TRUE(cov->viewOnly);
}

TEST(Evolvejson_Section, FillsDefaultsForMissingFields)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "CoverageConnection": { "login": "u" }
    })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    auto cov = cfg.section<CoverageConnection>("CoverageConnection");
    ASSERT_TRUE(cov.has_value()) << cov.error();
    EXPECT_EQ(cov->login, "u");
    EXPECT_TRUE(cov->password.empty());
    EXPECT_TRUE(cov->server.empty());
    EXPECT_FALSE(cov->viewOnly);
}

TEST(Evolvejson_Section, NestedPathViaSlash)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "Users": { "Migration": { "SqlDb": { "login": "admin", "server": "h:3306" } } }
    })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    auto sql = cfg.section<CoverageConnection>("Users/Migration/SqlDb");
    ASSERT_TRUE(sql.has_value()) << sql.error();
    EXPECT_EQ(sql->login, "admin");
    EXPECT_EQ(sql->server, "h:3306");
}

TEST(Evolvejson_Section, MissingPathReturnsError)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    auto cov = cfg.section<CoverageConnection>("CoverageConnection");
    EXPECT_FALSE(cov.has_value());
    EXPECT_NE(cov.error().find("not found"), std::string::npos);
}

TEST(Evolvejson_Section, SectionOrFallbacksWhenMissing)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    CoverageConnection fallback;
    fallback.login = "fallback";
    auto cov = cfg.sectionOr<CoverageConnection>("Nope", fallback);
    EXPECT_EQ(cov.login, "fallback");
}

TEST(Evolvejson_Section, BeforeLoadReturnsError)
{
    ScopedTempDir dir;
    ConfigFile cfg{ dir.file("never.json"), 1 };
    auto cov = cfg.section<CoverageConnection>("CoverageConnection");
    EXPECT_FALSE(cov.has_value());
    EXPECT_NE(cov.error().find("before load()"), std::string::npos);
}

// ============================================================================
// dumpMasked
// ============================================================================

TEST(Evolvejson_Mask, ReplacesSecretsAtAnyDepth)
{
    Json j = {
        { "login", "user" },
        { "password", "secret" },
        { "nested", {
            { "token", "abc" },
            { "apikey", "xyz" },
            { "keep", "visible" }
        }}
    };

    auto dumped = evolvejson::dumpMasked(j, { "password", "token", "apikey" });

    EXPECT_NE(dumped.find("\"user\""),    std::string::npos);
    EXPECT_NE(dumped.find("\"visible\""), std::string::npos);
    EXPECT_NE(dumped.find("\"***\""),     std::string::npos);
    EXPECT_EQ(dumped.find("secret"),      std::string::npos);
    EXPECT_EQ(dumped.find("abc"),         std::string::npos);
    EXPECT_EQ(dumped.find("xyz"),         std::string::npos);
}

TEST(Evolvejson_Mask, KeyMatchIsCaseInsensitive)
{
    Json j = { { "PASSWORD", "s" }, { "Token", "t" } };
    auto dumped = evolvejson::dumpMasked(j, { "password", "token" });
    EXPECT_EQ(dumped.find("\"s\""), std::string::npos);
    EXPECT_EQ(dumped.find("\"t\""), std::string::npos);
}

TEST(Evolvejson_Mask, MasksInsideArrays)
{
    Json j = {
        { "items", Json::array({
            { { "password", "a" } },
            { { "password", "b" } }
        })}
    };
    auto dumped = evolvejson::dumpMasked(j, { "password" });
    EXPECT_EQ(dumped.find("\"a\""), std::string::npos);
    EXPECT_EQ(dumped.find("\"b\""), std::string::npos);
    EXPECT_EQ(std::count(dumped.begin(), dumped.end(), '*'), 6);
}

TEST(Evolvejson_Mask, RespectsFormatOptionsWhilePreservingMasking)
{
    Json j = { { "password", "secret" }, { "user", "alice" } };
    auto dumped = evolvejson::dumpMasked(j, { "password" }, evolvejson::FormatOptions{ .indent = -1 });

    // Compact output: no newlines.
    EXPECT_EQ(dumped.find('\n'), std::string::npos);

    // Masking still applied through the FormatOptions overload.
    EXPECT_EQ(dumped.find("\"secret\""), std::string::npos);
    EXPECT_NE(dumped.find("\"***\""),    std::string::npos);
    EXPECT_NE(dumped.find("\"alice\""),  std::string::npos);
}

// ============================================================================
// onAfterLoad
// ============================================================================

// ============================================================================
// Section ordering
// ============================================================================

TEST(Evolvejson_Order, ReordersTopLevelKeys)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "AppCfg": { "appId": 1 },
        "Version": 1,
        "CoverageConnection": { "login": "u" },
        "Unknown": 42
    })");

    ConfigFile cfg{ cfgPath, /*targetVersion=*/1 };
    cfg.setSectionOrder({ "Version", "AppCfg", "CoverageConnection" });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_TRUE(res->wasRewritten);

    // In-memory document is reordered.
    std::vector<std::string> keys;
    for (const auto& [k, _] : res->json.items()) {
        keys.push_back(k);
    }
    ASSERT_EQ(keys.size(), 4u);
    EXPECT_EQ(keys[0], "Version");
    EXPECT_EQ(keys[1], "AppCfg");
    EXPECT_EQ(keys[2], "CoverageConnection");
    EXPECT_EQ(keys[3], "Unknown");

    // File on disk reflects new order.
    auto reread = nlohmann::ordered_json::parse(readFile(cfgPath));
    std::vector<std::string> diskKeys;
    for (const auto& [k, _] : reread.items()) {
        diskKeys.push_back(k);
    }
    EXPECT_EQ(diskKeys[0], "Version");
    EXPECT_EQ(diskKeys[1], "AppCfg");
    EXPECT_EQ(diskKeys[2], "CoverageConnection");
}

TEST(Evolvejson_Order, NoRewriteWhenAlreadyOrdered)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "AppCfg": { "appId": 1 } })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder({ "Version", "AppCfg" });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_FALSE(res->wasRewritten);
}

TEST(Evolvejson_Order, NestedPathReordered)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "RiskCfg": { "ActionDelaySec": 600, "RiskOn": false, "UseTrLimitsDb": true }
    })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder("RiskCfg", { "RiskOn", "UseTrLimitsDb", "ActionDelaySec" });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_TRUE(res->wasRewritten);

    std::vector<std::string> keys;
    for (const auto& [k, _] : res->json["RiskCfg"].items()) {
        keys.push_back(k);
    }
    ASSERT_EQ(keys.size(), 3u);
    EXPECT_EQ(keys[0], "RiskOn");
    EXPECT_EQ(keys[1], "UseTrLimitsDb");
    EXPECT_EQ(keys[2], "ActionDelaySec");
}

TEST(Evolvejson_Order, MissingPathSilentlyIgnored)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder("DoesNotExist", { "a", "b" });

    auto res = cfg.load();
    EXPECT_TRUE(res.has_value()) << (res ? "" : res.error());
}

TEST(Evolvejson_Order, AppliedAfterMigrationAddsNewSection)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "Existing": {} })");

    ConfigFile cfg{ cfgPath, 2 };
    cfg.addMigration(1, 2, "add Intro",
        [](Json& j) { j["Intro"] = { {"hello", true} }; });
    cfg.setSectionOrder({ "Version", "Intro", "Existing" });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();

    std::vector<std::string> keys;
    for (const auto& [k, _] : res->json.items()) {
        keys.push_back(k);
    }
    ASSERT_GE(keys.size(), 3u);
    EXPECT_EQ(keys[0], "Version");
    EXPECT_EQ(keys[1], "Intro");
    EXPECT_EQ(keys[2], "Existing");
}

// ============================================================================
// Formatting
// ============================================================================

TEST(Evolvejson_Format, CustomIndent2Spaces)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({"Version":1,"a":1})");

    evolvejson::LoadOptions opts;
    opts.format.indent = 2;

    ConfigFile cfg{ cfgPath, 2, opts };
    cfg.addMigration(1, 2, "bump", [](Json& j) { j["b"] = 2; });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();

    const auto contents = readFile(cfgPath);
    // Indent is 2 spaces, so a top-level key starts with exactly two spaces.
    EXPECT_NE(contents.find("\n  \"a\""), std::string::npos);
    EXPECT_EQ(contents.find("\n    \"a\""), std::string::npos);
}

TEST(Evolvejson_Format, TabIndent)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({"Version":1})");

    evolvejson::LoadOptions opts;
    opts.format.indent = 1;
    opts.format.indentChar = '\t';

    ConfigFile cfg{ cfgPath, 2, opts };
    cfg.addMigration(1, 2, "bump", [](Json& j) { j["b"] = 2; });

    ASSERT_TRUE(cfg.load().has_value());
    const auto contents = readFile(cfgPath);
    EXPECT_NE(contents.find("\n\t\""), std::string::npos);
}

TEST(Evolvejson_Format, CompactOutputWhenIndentIsMinusOne)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({"Version":1,"x":"y"})");

    evolvejson::LoadOptions opts;
    opts.format.indent = -1;

    ConfigFile cfg{ cfgPath, 2, opts };
    cfg.addMigration(1, 2, "bump", [](Json& j) { j["b"] = 2; });

    ASSERT_TRUE(cfg.load().has_value());
    const auto contents = readFile(cfgPath);
    // Compact mode → no newlines.
    EXPECT_EQ(contents.find('\n'), std::string::npos);
}

// ============================================================================
// Dump helpers (document + section, mask-by-default)
// ============================================================================

TEST(Evolvejson_Dump, DumpDocumentUsesSavedFormatAndMasksDefaults)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "CoverageConnection": { "login": "u", "password": "secret" }
    })");

    evolvejson::LoadOptions opts;
    opts.format.indent = 2;
    ConfigFile cfg{ cfgPath, 1, opts };

    ASSERT_TRUE(cfg.load().has_value());

    const auto s = cfg.dumpDocument();
    // Default secretKeys contain "password"; value must be redacted.
    EXPECT_EQ(s.find("\"secret\""), std::string::npos);
    EXPECT_NE(s.find("\"***\""),    std::string::npos);
    // Login stays visible.
    EXPECT_NE(s.find("\"u\""),      std::string::npos);
    // Indent is 2 (saved format), so top-level key begins with 2 spaces.
    EXPECT_NE(s.find("\n  \"Version\""), std::string::npos);
}

TEST(Evolvejson_Dump, DumpDocumentHonoursOverrideFormat)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "x": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    const auto s = cfg.dumpDocument({ .indent = -1 });
    EXPECT_EQ(s.find('\n'), std::string::npos);
}

TEST(Evolvejson_Dump, DumpSectionByPath)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "CoverageConnection": { "login": "u", "password": "s" }
    })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    const auto s = cfg.dumpSection("CoverageConnection");
    EXPECT_NE(s.find("\"u\""),   std::string::npos);
    EXPECT_EQ(s.find("\"s\""),   std::string::npos);
    EXPECT_NE(s.find("\"***\""), std::string::npos);
    EXPECT_EQ(s.find("\"Version\""), std::string::npos);
}

TEST(Evolvejson_Dump, DumpSectionMissingPathReturnsEmpty)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    EXPECT_TRUE(cfg.dumpSection("DoesNotExist").empty());
}

TEST(Evolvejson_Dump, DumpBeforeLoadReturnsEmpty)
{
    ScopedTempDir dir;
    ConfigFile cfg{ dir.file("never.json"), 1 };
    EXPECT_TRUE(cfg.dumpDocument().empty());
    EXPECT_TRUE(cfg.dumpSection("Any").empty());
}

TEST(Evolvejson_Dump, CustomSecretKeysInLoadOptions)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "Creds": { "login": "u", "password": "p", "internalToken": "t" }
    })");

    evolvejson::LoadOptions opts;
    opts.secretKeys = { "internalToken" };  // override default list

    ConfigFile cfg{ cfgPath, 1, opts };
    ASSERT_TRUE(cfg.load().has_value());

    const auto s = cfg.dumpSection("Creds");
    EXPECT_NE(s.find("\"p\""),   std::string::npos);
    EXPECT_EQ(s.find("\"t\""),   std::string::npos);
    EXPECT_NE(s.find("\"***\""), std::string::npos);
}

TEST(Evolvejson_Dump, FreeFunctionDumpNeverMasks)
{
    Json j = {
        { "login", "u" },
        { "password", "plain_secret" }
    };
    const auto s = evolvejson::dump(j, { .indent = -1 });
    EXPECT_NE(s.find("plain_secret"), std::string::npos);
}

TEST(Evolvejson_Callback, OnAfterLoadFiredOnce)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "hello": "world" })");

    ConfigFile cfg{ cfgPath, 1 };
    int calls = 0;
    std::string seenHello;
    cfg.onAfterLoad([&](const Json& j) {
        ++calls;
        if (j.contains("hello")) seenHello = j["hello"].get<std::string>();
    });

    ASSERT_TRUE(cfg.load().has_value());
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(seenHello, "world");
}

// ============================================================================
// onBeforeSave — covers the encrypt-on-save workflow semantics.
// ============================================================================

TEST(Evolvejson_BeforeSave, CapturingLambdaMutatesOnDisk)
{
    // Confirms a capturing lambda (by reference) reaches the hook intact and
    // its mutation lands on disk.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    // No Version yet — assumedLegacyVersion will trigger a rewrite, so
    // onBeforeSave fires as part of load()'s auto-rewrite.
    writeFile(cfgPath, R"({ "password": "plain" })");

    LoadOptions opts;
    opts.assumedLegacyVersion = 1;
    ConfigFile cfg{ cfgPath, 1, opts };

    const std::string pepper = "-ENC";
    cfg.onBeforeSave([&pepper](Json& j) {
        if (j.contains("password") && j["password"].is_string()) {
            j["password"] = j["password"].get<std::string>() + pepper;
        }
    });

    ASSERT_TRUE(cfg.load().has_value());

    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_EQ(onDisk["password"], "plain-ENC");
    // In-memory doc stayed pre-mutation.
    ASSERT_NE(cfg.document(), nullptr);
    EXPECT_EQ((*cfg.document())["password"], "plain");
}

TEST(Evolvejson_BeforeSave, InMemoryDocIsNotMutated)
{
    // Confirms: save() mutates only a private copy. Calling save() twice
    // with the same in-memory doc must produce the same on-disk result
    // (proves no double-encryption from accumulated mutations).
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "n": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.onBeforeSave([](Json& j) {
        j["n"] = j["n"].get<int>() + 100;  // would snowball if applied in-place
    });

    ASSERT_TRUE(cfg.load().has_value());

    Json doc = *cfg.document();
    ASSERT_TRUE(cfg.save(doc).has_value());
    EXPECT_EQ(Json::parse(readFile(cfgPath))["n"], 101);

    ASSERT_TRUE(cfg.save(doc).has_value());
    EXPECT_EQ(Json::parse(readFile(cfgPath))["n"], 101);  // still +100, not +200
    EXPECT_EQ(doc["n"], 1);                               // caller's doc untouched
}

TEST(Evolvejson_BeforeSave, FiresDuringLoadAutoRewrite)
{
    // Version missing → assumedLegacyVersion insertion → auto-rewrite.
    // The hook must run as part of that rewrite.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "hello": "world" })");

    LoadOptions opts;
    opts.assumedLegacyVersion = 1;
    ConfigFile cfg{ cfgPath, 1, opts };

    int fired = 0;
    cfg.onBeforeSave([&fired](Json& j) {
        ++fired;
        j["touched_by_hook"] = true;
    });

    ASSERT_TRUE(cfg.load().has_value());
    EXPECT_EQ(fired, 1);

    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_TRUE(onDisk.contains("touched_by_hook"));
    EXPECT_TRUE(onDisk["touched_by_hook"].get<bool>());
}

TEST(Evolvejson_BeforeSave, ThrowingHookAbortsSave)
{
    // A throwing hook must abort the write and return an error.
    // The pre-existing file content stays intact.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    const std::string original = R"({ "Version": 1, "x": 42 })";
    writeFile(cfgPath, original);

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    cfg.onBeforeSave([](Json&) {
        throw std::runtime_error("boom");
    });

    Json doc = *cfg.document();
    doc["x"] = 999;

    const auto result = cfg.save(doc);
    ASSERT_FALSE(result.has_value());
    EXPECT_NE(result.error().find("boom"), std::string::npos);

    // File on disk remains whatever was written during load()'s auto-rewrite
    // (or the original if no auto-rewrite). Either way, "x" is 42, not 999.
    EXPECT_EQ(Json::parse(readFile(cfgPath))["x"], 42);
}

TEST(Evolvejson_BeforeSave, NotCalledWhenAutoRewriteDisabled)
{
    // autoRewriteOnChange=false + no explicit save() => hook never fires.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "hello": "world" })");  // missing Version

    LoadOptions opts;
    opts.assumedLegacyVersion = 1;
    opts.autoRewriteOnChange  = false;
    ConfigFile cfg{ cfgPath, 1, opts };

    int fired = 0;
    cfg.onBeforeSave([&fired](Json&) { ++fired; });

    ASSERT_TRUE(cfg.load().has_value());
    EXPECT_EQ(fired, 0);
    // File still has no Version on disk (no rewrite).
    EXPECT_FALSE(Json::parse(readFile(cfgPath)).contains("Version"));
}

// ============================================================================
// UnknownKeyPolicy — driven exclusively by setSectionSchema.
// setSectionOrder is purely cosmetic and never participates in the policy.
// ============================================================================

TEST(Evolvejson_UnknownKeys, KeepPreservesUnknownAtEnd)
{
    // Keep = unknown keys trail after listed ones, no diagnostic.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "a": 1, "b": 2, "stray": "keep-me" })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Keep;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionOrder({ "Version", "a", "b" });
    cfg.setSectionSchema({ "Version", "a", "b" });  // explicit schema

    ASSERT_TRUE(cfg.load().has_value());
    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_TRUE(onDisk.contains("stray"));
    EXPECT_EQ(onDisk["stray"], "keep-me");
}

TEST(Evolvejson_UnknownKeys, DropRemovesAndTriggersRewrite)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "a": 1, "typo": 99, "b": 2 })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Drop;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionOrder({ "Version", "a", "b" });
    cfg.setSectionSchema({ "Version", "a", "b" });

    std::vector<std::pair<std::string, std::string>> seen;
    cfg.onUnknownKey([&seen](std::string_view p, std::string_view k) {
        seen.emplace_back(std::string(p), std::string(k));
    });

    LoadResult res;
    ASSERT_TRUE(cfg.load(res));
    EXPECT_TRUE(res.wasRewritten);

    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_FALSE(onDisk.contains("typo"));
    EXPECT_EQ(onDisk["a"], 1);
    EXPECT_EQ(onDisk["b"], 2);

    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].first, "");      // root path
    EXPECT_EQ(seen[0].second, "typo");
}

TEST(Evolvejson_UnknownKeys, WarnKeepsAndInvokesCallback)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "a": 1, "typo": 99 })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Warn;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionSchema({ "Version", "a" });

    int fired = 0;
    std::string seenKey;
    cfg.onUnknownKey([&](std::string_view, std::string_view k) {
        ++fired;
        seenKey = k;
    });

    ASSERT_TRUE(cfg.load().has_value());
    EXPECT_EQ(fired, 1);
    EXPECT_EQ(seenKey, "typo");

    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_TRUE(onDisk.contains("typo"));  // preserved
}

TEST(Evolvejson_UnknownKeys, WarnWithoutCallbackIsSilentNoop)
{
    // Default is Warn. With no callback registered, behaves like Keep:
    // no diagnostic, no rewrite.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "a": 1, "stray": "x" })");

    ConfigFile cfg{ cfgPath, 1 };  // default LoadOptions => Warn
    cfg.setSectionSchema({ "Version", "a" });

    LoadResult res;
    ASSERT_TRUE(cfg.load(res));
    EXPECT_FALSE(res.wasRewritten);
    EXPECT_TRUE(Json::parse(readFile(cfgPath)).contains("stray"));
}

TEST(Evolvejson_UnknownKeys, DropAtNestedPath)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "gRPC": { "port": 50051, "stray": true }
    })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Drop;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionSchema("gRPC", { "port" });

    std::string reportedPath;
    std::string reportedKey;
    cfg.onUnknownKey([&](std::string_view p, std::string_view k) {
        reportedPath = std::string(p);
        reportedKey  = std::string(k);
    });

    ASSERT_TRUE(cfg.load().has_value());
    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_FALSE(onDisk["gRPC"].contains("stray"));
    EXPECT_EQ(reportedPath, "gRPC");
    EXPECT_EQ(reportedKey, "stray");
}

TEST(Evolvejson_UnknownKeys, OrderRuleAloneDoesNotTrigger)
{
    // Regression: a setSectionOrder rule must NOT act as a schema allowlist.
    // Without an accompanying setSectionSchema, unknown keys are silently
    // preserved regardless of unknownKeys policy.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "a": 1, "extra": "ok" })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Drop;  // would be lethal under old behaviour
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionOrder({ "Version", "a" });  // only order, no schema

    int fired = 0;
    cfg.onUnknownKey([&](std::string_view, std::string_view) { ++fired; });

    LoadResult res;
    ASSERT_TRUE(cfg.load(res));
    EXPECT_EQ(fired, 0);
    EXPECT_TRUE(Json::parse(readFile(cfgPath)).contains("extra"));
}

namespace {
struct ServerSection {
    std::string host{ "localhost" };
    int         port{ 8080 };
    bool        tls{ false };
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(ServerSection, host, port, tls)
}

TEST(Evolvejson_OrderFromType, OrdersByStructFieldDeclarationOrder)
{
    // setSectionOrder<T>(path) derives the canonical layout from T's
    // NLOHMANN serialisation, which preserves struct field order.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    // Document keys are deliberately scrambled — out of struct order.
    writeFile(cfgPath, R"({ "Version": 1, "server": { "tls": true, "host": "h", "port": 9 } })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder<ServerSection>("server");

    ASSERT_TRUE(cfg.load().has_value());
    const std::string raw = readFile(cfgPath);
    const auto hostPos = raw.find("\"host\"");
    const auto portPos = raw.find("\"port\"");
    const auto tlsPos  = raw.find("\"tls\"");
    EXPECT_LT(hostPos, portPos);
    EXPECT_LT(portPos, tlsPos);
}

TEST(Evolvejson_UnknownKeys, SchemaFromTypeUsesStructFields)
{
    // setSectionSchema<T>() derives the known-keys set from T's NLOHMANN
    // serialization. Anything in the JSON not present in T is unknown.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "server": { "host": "h", "port": 9, "tls": true, "extras": "x" }
    })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Warn;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionSchema<ServerSection>("server");

    std::vector<std::string> seen;
    cfg.onUnknownKey([&](std::string_view, std::string_view k) {
        seen.emplace_back(k);
    });

    ASSERT_TRUE(cfg.load().has_value());
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0], "extras");
}

TEST(Evolvejson_UnknownKeys, UnknownBetweenListedTriggersReorder)
{
    // Canonical shape requires unknowns to trail. If an unknown sits
    // between listed keys, Keep must still reorder so unknowns end up
    // at the end — otherwise the on-disk layout drifts over time.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "a": 1, "stray": "x", "b": 2 })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Keep;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionOrder({ "Version", "a", "b" });

    LoadResult res;
    ASSERT_TRUE(cfg.load(res));
    EXPECT_TRUE(res.wasRewritten);

    // Verify that "stray" ended up after "b" on disk.
    const std::string raw = readFile(cfgPath);
    const auto aPos = raw.find("\"a\"");
    const auto bPos = raw.find("\"b\"");
    const auto sPos = raw.find("\"stray\"");
    ASSERT_NE(aPos, std::string::npos);
    ASSERT_NE(bPos, std::string::npos);
    ASSERT_NE(sPos, std::string::npos);
    EXPECT_LT(aPos, bPos);
    EXPECT_LT(bPos, sPos);
}

// ============================================================================
// Free-function reorderKeys — used by callers iterating array elements, where
// setSectionOrder cannot reach.
// ============================================================================

// ============================================================================
// Malformed Version field — must error, not silently overwrite.
// ============================================================================

TEST(Evolvejson_Version, StringVersionIsRejected)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": "2" })");

    ConfigFile cfg{ cfgPath, 2 };
    const auto res = cfg.load();
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("Invalid 'Version'"), std::string::npos);
    EXPECT_NE(res.error().find("expected unsigned integer"), std::string::npos);

    // File on disk unchanged — no silent overwrite.
    EXPECT_EQ(Json::parse(readFile(cfgPath))["Version"], "2");
}

TEST(Evolvejson_Version, FloatVersionIsRejected)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 2.5 })");

    ConfigFile cfg{ cfgPath, 2 };
    const auto res = cfg.load();
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("expected unsigned integer"), std::string::npos);
}

TEST(Evolvejson_Version, NegativeVersionIsRejected)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": -1 })");

    ConfigFile cfg{ cfgPath, 1 };
    const auto res = cfg.load();
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("non-negative"), std::string::npos);
}

TEST(Evolvejson_Version, MissingVersionStillInsertsLegacy)
{
    // Regression guard: "missing" and "malformed" must remain distinct.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "hello": "world" })");

    LoadOptions opts;
    opts.assumedLegacyVersion = 1;
    ConfigFile cfg{ cfgPath, 1, opts };

    LoadResult res;
    ASSERT_TRUE(cfg.load(res));
    EXPECT_EQ(res.loadedVersion, 1u);
    EXPECT_TRUE(res.wasRewritten);
    EXPECT_EQ(Json::parse(readFile(cfgPath))["Version"], 1);
}

// ============================================================================
// Atomic save via .tmp + rename — target stays intact on mid-write failure,
// no .tmp leftovers.
// ============================================================================

TEST(Evolvejson_AtomicSave, NoTmpLeftoverOnSuccess)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    Json doc = *cfg.document();
    doc["new_field"] = 42;
    ASSERT_TRUE(cfg.save(doc).has_value());

    const auto tmp = fs::path{ cfgPath }.concat(".tmp");
    EXPECT_FALSE(fs::exists(tmp));
}

TEST(Evolvejson_AtomicSave, BackupOnSaveFalseSkipsSnapshot)
{
    // Default (true): each save() produces a .bak. false: none appear.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    LoadOptions opts;
    opts.backupOnSave = false;
    ConfigFile cfg{ cfgPath, 1, opts };
    ASSERT_TRUE(cfg.load().has_value());

    Json doc = *cfg.document();
    for (int i = 0; i < 5; ++i) {
        doc["iter"] = i;
        ASSERT_TRUE(cfg.save(doc).has_value());
    }

    int bakCount = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) {
        if (e.path().filename().string().find(".bak") != std::string::npos) {
            ++bakCount;
        }
    }
    EXPECT_EQ(bakCount, 0);
}

TEST(Evolvejson_AtomicSave, BackupOnSaveDefaultTrueSnapshots)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };  // default backupOnSave = true
    ASSERT_TRUE(cfg.load().has_value());

    Json doc = *cfg.document();
    doc["x"] = 1;
    ASSERT_TRUE(cfg.save(doc).has_value());

    int bakCount = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) {
        if (e.path().filename().string().find(".bak") != std::string::npos) {
            ++bakCount;
        }
    }
    EXPECT_GT(bakCount, 0);
}

TEST(Evolvejson_AtomicSave, ThrowingHookLeavesNoTmpAndKeepsOriginal)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    const std::string original = R"({ "Version": 1, "x": 42 })";
    writeFile(cfgPath, original);

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    cfg.onBeforeSave([](Json&) { throw std::runtime_error("fail mid-save"); });

    Json doc = *cfg.document();
    doc["x"] = 999;
    const auto result = cfg.save(doc);
    ASSERT_FALSE(result.has_value());

    // Original untouched — atomic rename never happened.
    EXPECT_EQ(Json::parse(readFile(cfgPath))["x"], 42);
    // No .tmp leftover from the aborted attempt.
    const auto tmp = fs::path{ cfgPath }.concat(".tmp");
    EXPECT_FALSE(fs::exists(tmp));
}

TEST(Evolvejson_Reorder, NoOpWhenAlreadyCanonical)
{
    Json obj = Json::parse(R"({ "a": 1, "b": 2, "stray": "x" })");
    const std::array<std::string_view, 2> canon{ "a", "b" };
    EXPECT_FALSE(evolvejson::reorderKeys(obj, canon));
}

TEST(Evolvejson_Reorder, MovesListedToFront)
{
    Json obj = Json::parse(R"({ "b": 2, "a": 1 })");
    const std::array<std::string_view, 2> canon{ "a", "b" };
    ASSERT_TRUE(evolvejson::reorderKeys(obj, canon));

    const std::string s = obj.dump();
    EXPECT_LT(s.find("\"a\""), s.find("\"b\""));
}

TEST(Evolvejson_Reorder, UnknownsTrailAfterRebuild)
{
    Json obj = Json::parse(R"({ "a": 1, "stray": "x", "b": 2 })");
    const std::array<std::string_view, 2> canon{ "a", "b" };
    ASSERT_TRUE(evolvejson::reorderKeys(obj, canon));

    const std::string s = obj.dump();
    EXPECT_LT(s.find("\"a\""),     s.find("\"b\""));
    EXPECT_LT(s.find("\"b\""),     s.find("\"stray\""));
}

TEST(Evolvejson_Reorder, NotObjectIsNoop)
{
    Json arr = Json::parse(R"([1, 2, 3])");
    const std::array<std::string_view, 1> canon{ "a" };
    EXPECT_FALSE(evolvejson::reorderKeys(arr, canon));
}

// ============================================================================
// Migration conflict detection — two migrations with the same fromVersion
// used to be "first registered wins" (UB). Now it's an error.
// ============================================================================

TEST(Evolvejson_MigrationConflict, DuplicateFromVersionFailsLoad)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "x": 1 })");

    ConfigFile cfg{ cfgPath, 2 };
    cfg.addMigration(1, 2, "First rule", [](Json&) {});
    cfg.addMigration(1, 3, "Second rule", [](Json&) {});

    const auto res = cfg.load();
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("Duplicate migration"), std::string::npos);
    EXPECT_NE(res.error().find("fromVersion=1"),        std::string::npos);
    EXPECT_NE(res.error().find("First rule"),           std::string::npos);
    EXPECT_NE(res.error().find("Second rule"),          std::string::npos);

    // File on disk unchanged — load aborted before touching anything.
    EXPECT_EQ(Json::parse(readFile(cfgPath))["Version"], 1);
}

TEST(Evolvejson_MigrationConflict, UniqueMigrationsLoadFine)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 3 };
    cfg.addMigration(1, 2, "1->2", [](Json& j) { j["step1"] = true; });
    cfg.addMigration(2, 3, "2->3", [](Json& j) { j["step2"] = true; });

    LoadResult r;
    ASSERT_TRUE(cfg.load(r));
    EXPECT_EQ(r.finalVersion, 3u);
}

TEST(Evolvejson_MigrationConflict, NonProgressingToVersionRejected)
{
    // toVersion <= fromVersion would infinite-loop the apply phase.
    // Must be rejected before load() touches the file.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    {
        ConfigFile cfg{ cfgPath, 2 };
        cfg.addMigration(2, 2, "self-loop", [](Json&) {});
        const auto res = cfg.load();
        ASSERT_FALSE(res.has_value());
        EXPECT_NE(res.error().find("must be strictly greater"), std::string::npos);
        EXPECT_NE(res.error().find("self-loop"),                 std::string::npos);
    }
    {
        ConfigFile cfg{ cfgPath, 2 };
        cfg.addMigration(3, 1, "backwards", [](Json&) {});
        const auto res = cfg.load();
        ASSERT_FALSE(res.has_value());
        EXPECT_NE(res.error().find("must be strictly greater"), std::string::npos);
    }
}

TEST(Evolvejson_MigrationConflict, DetectionPredatesFileAccess)
{
    // Conflict is detected before the file is opened — so a broken config
    // plus a broken migration list should surface the migration error, not
    // the file error.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("does-not-exist.json");
    // Deliberately do NOT create the file.

    ConfigFile cfg{ cfgPath, 2 };
    cfg.addMigration(1, 2, "A", [](Json&) {});
    cfg.addMigration(1, 2, "B", [](Json&) {});

    const auto res = cfg.load();
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().find("Duplicate migration"), std::string::npos);
    EXPECT_EQ(res.error().find("not found"), std::string::npos);  // file-check skipped
}

TEST(Evolvejson_Reorder, AcceptsOwningStringContainer)
{
    Json obj = Json::parse(R"({ "b": 2, "a": 1 })");
    const std::vector<std::string> canon{ "a", "b" };
    ASSERT_TRUE(evolvejson::reorderKeys(obj, canon));
    EXPECT_LT(obj.dump().find("\"a\""), obj.dump().find("\"b\""));
}

// ============================================================================
// Masking: case-insensitive matching still works after the transparent-set
// refactor (no per-key allocation path must not regress functionality).
// ============================================================================

TEST(Evolvejson_Masking, CaseInsensitiveMatchAcrossCasings)
{
    const Json j = Json::parse(R"({
        "password": "p1",
        "Password": "p2",
        "PASSWORD": "p3",
        "PassWord": "p4",
        "user": "keep"
    })");
    const auto out = evolvejson::dumpMasked(j, { "password" });
    const auto parsed = Json::parse(out);
    EXPECT_EQ(parsed["password"], "***");
    EXPECT_EQ(parsed["Password"], "***");
    EXPECT_EQ(parsed["PASSWORD"], "***");
    EXPECT_EQ(parsed["PassWord"], "***");
    EXPECT_EQ(parsed["user"], "keep");
}

TEST(Evolvejson_Masking, NestedObjectValuesCollapseToMaskedString)
{
    const Json j = Json::parse(R"({
        "credentials": { "user": "x", "password": "y" },
        "kept": 1
    })");
    const auto parsed = Json::parse(evolvejson::dumpMasked(j, { "credentials" }));
    EXPECT_EQ(parsed["credentials"], "***");
    EXPECT_EQ(parsed["kept"], 1);
}

TEST(Evolvejson_Masking, NullValueStaysNullNotMasked)
{
    const Json j = Json::parse(R"({ "password": null, "kept": 1 })");
    const auto parsed = Json::parse(evolvejson::dumpMasked(j, { "password" }));
    EXPECT_TRUE(parsed["password"].is_null());
}

TEST(Evolvejson_UnknownKeys, DropWithNoSchemaRuleIsNoop)
{
    // Without a registered setSectionSchema rule, the object is not
    // subject to any allowlist. Drop policy is irrelevant there.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "gRPC": { "whatever": 1 } })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Drop;
    ConfigFile cfg{ cfgPath, 1, opts };
    // Schema only on root. gRPC has no schema rule → untouched.
    cfg.setSectionSchema({ "Version", "gRPC" });

    int fired = 0;
    cfg.onUnknownKey([&](std::string_view, std::string_view) { ++fired; });

    ASSERT_TRUE(cfg.load().has_value());
    EXPECT_EQ(fired, 0);
    const auto onDisk = Json::parse(readFile(cfgPath));
    EXPECT_TRUE(onDisk["gRPC"].contains("whatever"));
}

// ============================================================================
// save() skip-if-identical: a save() whose serialised bytes match the
// existing file is a complete no-op — no .bak, no .tmp, no rewrite.
// ============================================================================

TEST(Evolvejson_AtomicSave, IdenticalSaveSkipsBackup)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "x": 1 })");

    ConfigFile cfg{ cfgPath, 1 }; // default backupOnSave = true
    ASSERT_TRUE(cfg.load().has_value());

    auto countBaks = [&] {
        int n = 0;
        for (const auto& e : fs::directory_iterator(dir.path)) {
            if (e.path().filename().string().find(".bak") != std::string::npos) {
                ++n;
            }
        }
        return n;
    };

    // First save canonicalises on-disk formatting (may add a .bak — depends
    // on whether the original compact bytes already happen to match).
    Json doc = *cfg.document();
    ASSERT_TRUE(cfg.save(doc).has_value());
    const int baseline = countBaks();

    // Second save with byte-identical content must be a complete no-op.
    ASSERT_TRUE(cfg.save(doc).has_value());
    EXPECT_EQ(countBaks(), baseline);

    // .tmp must not linger either.
    const auto tmp = fs::path{ cfgPath }.concat(".tmp");
    EXPECT_FALSE(fs::exists(tmp));
}

TEST(Evolvejson_AtomicSave, ChangedContentStillSavesAndBacksUp)
{
    // Counter-test: skip-if-identical must NOT swallow real changes.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "x": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    ASSERT_TRUE(cfg.load().has_value());

    Json doc = *cfg.document();
    doc["x"] = 2;
    ASSERT_TRUE(cfg.save(doc).has_value());
    EXPECT_EQ(Json::parse(readFile(cfgPath))["x"], 2);

    int bakCount = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) {
        if (e.path().filename().string().find(".bak") != std::string::npos) {
            ++bakCount;
        }
    }
    EXPECT_GT(bakCount, 0);
}

TEST(Evolvejson_AtomicSave, IdenticalSaveAfterHookIsNoop)
{
    // onBeforeSave that yields the same bytes as on disk must still be a
    // no-op — the hook output is what's compared, not the input.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1, "x": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.onBeforeSave([](Json&) { /* no-op hook */ });
    ASSERT_TRUE(cfg.load().has_value());

    // Canonicalise via a real first save.
    Json doc = *cfg.document();
    ASSERT_TRUE(cfg.save(doc).has_value());

    const auto before = readFile(cfgPath);
    ASSERT_TRUE(cfg.save(doc).has_value());
    EXPECT_EQ(readFile(cfgPath), before);
}

// ============================================================================
// setSectionOrder wildcard `*` — applies the rule to every array element /
// object value at that segment, recurses for deeper wildcards.
// ============================================================================

TEST(Evolvejson_OrderWildcard, AppliesToEveryArrayElement)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "DataConnections": [
            { "url": "u1", "type": "MT4" },
            { "url": "u2", "type": "MT5" }
        ]
    })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder("DataConnections/*", { "type", "url" });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_TRUE(res->wasRewritten);

    for (const auto& el : res->json["DataConnections"]) {
        std::vector<std::string> ks;
        for (const auto& [k, _] : el.items()) ks.push_back(k);
        ASSERT_EQ(ks.size(), 2u);
        EXPECT_EQ(ks[0], "type");
        EXPECT_EQ(ks[1], "url");
    }
}

TEST(Evolvejson_OrderWildcard, NestedWildcardWalksTwoLevels)
{
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "DataConnections": [
            {
                "url": "u1",
                "virtualServers": [
                    { "name": "n", "serverId": 1 },
                    { "name": "m", "serverId": 2 }
                ]
            }
        ]
    })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder("DataConnections/*/virtualServers/*", { "serverId", "name" });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value()) << res.error();

    for (const auto& vs : res->json["DataConnections"][0]["virtualServers"]) {
        std::vector<std::string> ks;
        for (const auto& [k, _] : vs.items()) ks.push_back(k);
        ASSERT_EQ(ks.size(), 2u);
        EXPECT_EQ(ks[0], "serverId");
        EXPECT_EQ(ks[1], "name");
    }
}

TEST(Evolvejson_OrderWildcard, NoOpOnAlreadyCanonicalArray)
{
    // Idempotent: second load must not request a rewrite.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "items": [ { "a": 1, "b": 2 }, { "a": 3, "b": 4 } ]
    })");

    auto run = [&] {
        ConfigFile cfg{ cfgPath, 1 };
        cfg.setSectionOrder("items/*", { "a", "b" });
        return cfg.load();
    };

    auto first = run();
    ASSERT_TRUE(first.has_value());
    auto second = run();
    ASSERT_TRUE(second.has_value());
    EXPECT_FALSE(second->wasRewritten);
}

TEST(Evolvejson_OrderWildcard, MissingArraySilentlyIgnored)
{
    // A wildcard rule pointing at a non-existent path is a no-op,
    // matching the existing behaviour for plain paths.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({ "Version": 1 })");

    ConfigFile cfg{ cfgPath, 1 };
    cfg.setSectionOrder("missing/*", { "a" });

    auto res = cfg.load();
    EXPECT_TRUE(res.has_value()) << (res ? "" : res.error());
}

TEST(Evolvejson_SchemaWildcard, DropPolicyAppliesPerElement)
{
    // Under Drop, unknown keys inside each array element are removed.
    // Wildcard `*` works for setSectionSchema the same way it does for
    // setSectionOrder.
    ScopedTempDir dir;
    const auto cfgPath = dir.file("config.json");
    writeFile(cfgPath, R"({
        "Version": 1,
        "items": [ { "a": 1, "stray": "x" }, { "a": 2, "stray": "y" } ]
    })");

    LoadOptions opts;
    opts.unknownKeys = evolvejson::UnknownKeyPolicy::Drop;
    ConfigFile cfg{ cfgPath, 1, opts };
    cfg.setSectionSchema("items/*", { "a" });

    int dropped = 0;
    cfg.onUnknownKey([&](std::string_view, std::string_view) { ++dropped; });

    auto res = cfg.load();
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(dropped, 2);

    for (const auto& el : res->json["items"]) {
        EXPECT_FALSE(el.contains("stray"));
        EXPECT_TRUE(el.contains("a"));
    }
}
