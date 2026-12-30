// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/library/game_move.h"

#include <algorithm>
#include <system_error>
#include <utility>
#include <vector>

#include "common/logging.h"
#include "jadyx/content/content_actions.h"
#include "jadyx/library/favorites.h"
#include "jadyx/library/play_history.h"
#include "jadyx/pulse/pulse_sessions.h"
#include "jadyx/storage/file_move.h"
#include "jadyx/storage/storage_location.h"

namespace Jadyx {
namespace {
namespace fs = std::filesystem;

/// As the library's scan names a dump (LibraryEntry::launch_path).
std::string LaunchPath(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

/// The pin and the play time are only niceties: a failed save loses nothing else, so it is
/// logged by its owner and never undoes the move.
void CarryRecords(const std::vector<std::pair<std::string, std::string>>& renamed) {
    auto favorites = LoadFavorites();
    auto history = LoadPlayHistory();
    bool pins{}, plays{};
    for (const auto& [from, to] : renamed) {
        if (favorites.erase(from)) {
            favorites.insert(to);
            pins = true;
        }
        if (auto record = history.extract(from)) {
            history.insert_or_assign(to, std::move(record.mapped()));
            plays = true;
        }
    }
    if (pins) SaveFavorites(favorites);
    if (plays) SavePlayHistory(history);
}
} // namespace

std::string MoveGame(const fs::path& root, const GameFiles& game, bool developer, std::stop_token stop,
                     const std::function<void(std::uint64_t, std::uint64_t)>& progress) {
    if (game.external || game.files.empty()) return "external";
    if (developer && !DeveloperStorageAvailable()) return "destination";
    std::vector<FileMove> moves;
    std::vector<std::pair<std::string, std::string>> renamed;
    for (const auto& file : game.files) {
        // Dumps on D: are named by their absolute path, the internal ones from the games folder.
        const bool there = file.is_absolute();
        if (there == developer) continue;
        if (there && !InDeveloperGames(file)) return "missing";
        const auto relative = (there ? file.lexically_normal().lexically_relative(DeveloperGames()) : file.lexically_normal());
        if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") return "missing";
        // Written as the scan writes them, so the records find the game again.
        moves.push_back({there ? file : root / file, developer ? DeveloperGames() / relative : root / relative});
        renamed.emplace_back(LaunchPath(there ? root / file : moves.back().from), LaunchPath(moves.back().to));
    }
    if (moves.empty()) return {};
    for (const auto& [from, to] : renamed)
        if (const auto kept = PulseSessions::Find(from); kept && kept->current) return "pulse";

    const auto& volume = moves.front().to;
    auto error = MoveFiles(moves, StorageReserveFor(volume), stop, progress, [&] {
        // The updates/DLC first: without them the game would start as another version.
        if (!Content::MoveSources(game.application, renamed)) return false;
        CarryRecords(renamed);
        return true;
    });
    if (error.empty() || error == "original") {
        for (const auto& [from, to] : renamed) PulseSessions::Discard(from); // Only ones no build resumes.
        LOG_INFO(Frontend, "Game {:016X}: {} file(s) moved to {}{}", game.application, moves.size(),
                 developer ? "developer" : "internal", error.empty() ? "" : ", an original could not be deleted");
    } else {
        LOG_WARNING(Frontend, "Game {:016X}: not moved to {}: {}", game.application,
                    developer ? "developer" : "internal", error);
    }
    return error;
}

void DropUnfinishedGameMoves(const fs::path& root) {
    DropUnfinishedMoves(root);
    if (DeveloperStorageAvailable()) DropUnfinishedMoves(DeveloperGames());
}

} // namespace Jadyx
