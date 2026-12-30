// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace Jadyx {
/// Launch path the library returns to run the firmware's Mii editor instead of a game.
inline constexpr std::string_view MiiEditorLaunch = "jadyx:mii-editor";

struct LibraryEntry {
    std::filesystem::path relative_path;
    std::wstring name;
    std::wstring developer;
    std::vector<unsigned char> icon;
    bool metadata_loaded{}; ///< Title and icon requested for the visible window.
    bool title_loaded{};    ///< Title and developer known (from the game or the cache).
    std::string launch_path; // Absolute internal path or token-scoped external identity.
    std::wstring source_name;
    std::uint64_t program_id{};              ///< Known with the title; 0 for homebrew.
    std::array<std::uint8_t, 8> build_id{}; ///< The main module's, as cheat files are named.
    std::wstring display_version; ///< Effective NACP version, e.g. 2.0.0.
    std::wstring pulse_saved; ///< When the kept Pulse session was saved; empty without one.
    bool pulse_current{};     ///< That session is of a Pulse version this build reads.
    std::uint64_t play_seconds{}; ///< Time played (play_history.h); counted only with play time on.
    std::int64_t last_played{};   ///< Unix seconds of the last launch; 0 = never played.
    std::int64_t added{};         ///< Unix seconds the file arrived (its creation); 0 = unknown.
    bool pinned{};                ///< Pinned by the player (favorites.h).
    std::uint64_t stamp{};        ///< LibraryCache::Stamp of a file found on a USB drive; 0 = unknown.
    bool add_on{};                ///< Found on a USB drive and holds only an update or DLC: not a game.
};
/// The extensions the library lists, lower case with the dot: packages (also compressed),
/// homebrew, and a loose program NCA.
inline bool IsGameExtension(std::string_view ext) {
    return ext == ".nsp" || ext == ".xci" || ext == ".nro" || ext == ".nsz" || ext == ".xcz" || ext == ".nca";
}

/// Drops the NCAs of an extracted package or firmware from entries[first..]: their folder carries
/// a .cnmt.nca, and its parts are not games one by one. Scans only see names, never contents.
template <typename Entry> void DropPackageParts(std::vector<Entry>& entries, std::size_t first = 0) {
    const auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    };
    std::set<std::filesystem::path> packages;
    for (auto i = first; i < entries.size(); ++i)
        if (lower(entries[i].relative_path.filename().string()).ends_with(".cnmt.nca"))
            packages.insert(entries[i].relative_path.parent_path());
    if (packages.empty()) return;
    entries.erase(std::remove_if(entries.begin() + static_cast<std::ptrdiff_t>(first), entries.end(), [&](const Entry& e) {
        return lower(e.relative_path.extension().string()) == ".nca" && packages.contains(e.relative_path.parent_path());
    }), entries.end());
}

struct LibraryScan {
    std::vector<LibraryEntry> entries;
    std::string error;
    bool limited{};
    bool missing_root{}; ///< The internal games folder does not exist.
};

// Only enumerate names: never open multi-gigabyte containers during a scan.
// Skip links, cap traversal, and tolerate inaccessible entries in the sandbox.
inline LibraryScan ScanGameLibrary(const std::filesystem::path& root,
                                   std::stop_token stop = {}) {
    LibraryScan result;
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
        // Not an error by itself: games can all live in external folders.
        result.missing_root = true;
        if (ec) result.error = ec.message();
        return result;
    }
    auto it = std::filesystem::recursive_directory_iterator{
        root, std::filesystem::directory_options::skip_permission_denied, ec};
    const auto end = std::filesystem::recursive_directory_iterator{};
    unsigned visited = 0;
    for (; !ec && it != end && !stop.stop_requested(); it.increment(ec)) {
        if (++visited > 10000) {
            result.limited = true;
            break;
        }
        const auto status = it->symlink_status(ec);
        if (ec) break;
        if (std::filesystem::is_symlink(status)) {
            it.disable_recursion_pending();
            continue;
        }
        if (it.depth() >= 4) it.disable_recursion_pending();
        if (!std::filesystem::is_regular_file(status)) continue;
        auto ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!IsGameExtension(ext)) continue;
        result.entries.push_back({it->path().lexically_relative(root),
                                  it->path().stem().wstring()});
    }
    DropPackageParts(result.entries);
    if (ec) result.error = ec.message();
    std::sort(result.entries.begin(), result.entries.end(), [](const auto& a, const auto& b) {
        return a.relative_path < b.relative_path;
    });
    return result;
}

// A rescan after a storage job finds mostly the same dumps: give them back the titles already
// read, so neither the grid nor the portal goes blank while one game's metadata is read again.
// Icons are not kept: the visible window reloads them from the cache.
inline void KeepKnownTitles(const std::vector<LibraryEntry>& known, std::vector<LibraryEntry>& entries) {
    for (auto& entry : entries) {
        const auto found = std::find_if(known.begin(), known.end(),
            [&](const auto& k) { return k.title_loaded && k.launch_path == entry.launch_path; });
        if (found == known.end()) continue;
        entry.name = found->name;
        entry.developer = found->developer;
        entry.display_version = found->display_version;
        entry.program_id = found->program_id;
        entry.build_id = found->build_id;
        entry.title_loaded = true;
    }
}
} // namespace Jadyx
