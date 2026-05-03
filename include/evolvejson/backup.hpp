#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace evolvejson {

/// @brief Produces versioned `.bak` copies of the config file before it is rewritten.
///
/// Strategy:
///   - On each call, copies source → <dir>/<stem>.v<N>.bak<ext>
///   - <N> is the schema version of the file about to be overwritten
///   - If a backup for the same version already exists, appends a numeric suffix
///     to avoid overwriting an earlier snapshot
///   - Optional retention: keep at most K most-recent backups, delete older ones
class Backup {
public:
    /// @param dir        destination directory for backups. Empty = same dir as source.
    /// @param keepLast   number of backup files to retain; 0 = keep all.
    explicit Backup(std::filesystem::path dir = {}, std::size_t keepLast = 0)
        : m_dir(std::move(dir)),
          m_keepLast(keepLast) {}

    /// @brief Copy source to a versioned backup. No-op if source does not exist.
    /// @return created backup path, or empty on no-op / error.
    [[nodiscard]] std::filesystem::path snapshot(const std::filesystem::path& source, uint32_t version) const {
        namespace fs = std::filesystem;
        std::error_code ec;

        if (!fs::exists(source, ec) || ec) {
            return {};
        }

        const fs::path targetDir = m_dir.empty() ? source.parent_path() : m_dir;
        if (!targetDir.empty()) {
            fs::create_directories(targetDir, ec);
            if (ec) {
                return {};
            }
        }

        const std::string stem = source.stem().string();
        const std::string ext = source.extension().string();
        const std::string baseName = stem + ".v" + std::to_string(version) + ".bak" + ext;

        fs::path target = targetDir.empty() ? fs::path{ baseName } : targetDir / baseName;

        // Ensure uniqueness if a backup for this version already exists.
        int suffix = 1;
        while (fs::exists(target, ec)) {
            const std::string uniqueName =
                stem + ".v" + std::to_string(version) + ".bak." + std::to_string(suffix) + ext;
            target = targetDir.empty() ? fs::path{ uniqueName } : targetDir / uniqueName;
            ++suffix;
        }

        fs::copy_file(source, target, fs::copy_options::none, ec);
        if (ec) {
            return {};
        }

        if (m_keepLast > 0) {
            pruneOldBackups(targetDir, stem, ext);
        }

        return target;
    }

private:
    /// @brief Delete backups beyond `m_keepLast` newest.
    /// Matches files named `<stem>.v<N>.bak[.<suffix>]<ext>` in `dir`.
    void pruneOldBackups(const std::filesystem::path& dir, const std::string& stem, const std::string& ext) const {
        namespace fs = std::filesystem;
        std::error_code ec;

        const std::string prefix = stem + ".v";
        const std::string marker = ".bak";

        std::vector<std::pair<fs::file_time_type, fs::path>> backups;

        const auto scanDir = dir.empty() ? fs::path{ "." } : dir;
        for (const auto& entry : fs::directory_iterator(scanDir, ec)) {
            if (ec) {
                break;
            }
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const std::string name = entry.path().filename().string();
            if (!name.starts_with(prefix)) {
                continue;
            }
            if (name.find(marker) == std::string::npos) {
                continue;
            }
            if (!ext.empty() && !name.ends_with(ext)) {
                continue;
            }

            auto mtime = entry.last_write_time(ec);
            if (ec) {
                continue;
            }
            backups.emplace_back(mtime, entry.path());
        }

        std::sort(backups.begin(), backups.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });

        for (std::size_t i = m_keepLast; i < backups.size(); ++i) {
            fs::remove(backups[i].second, ec);
        }
    }

    std::filesystem::path m_dir;
    std::size_t m_keepLast{ 0 };
};

} // namespace evolvejson
