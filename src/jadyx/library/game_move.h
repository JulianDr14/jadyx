// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Moves an installed game between the app's internal storage and Dev Mode's on D:. The console
// caps the internal one for every app together, so a few games fill it.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>

#include "jadyx/library/game_removal.h"

namespace Jadyx {

/// Moves the game's dumps to D: (`developer`) or back to `root`, keeping their subfolders. What
/// Jadyx knows by the game's path follows it: the pin, the play time and the updates/DLC read
/// from the dump itself. A kept Pulse session cannot (it names the file it was taken from), so the
/// game stays until the player resumes or discards it. Dumps already there, or in external
/// folders, are left alone. Returns an error word, empty on success: "external", "destination",
/// "pulse", or one of MoveFiles' (file_move.h).
std::string MoveGame(const std::filesystem::path& root, const GameFiles& game, bool developer,
                     std::stop_token stop, const std::function<void(std::uint64_t, std::uint64_t)>& progress);

/// Cleans what a move cut short left in both games folders. Run before a scan, never during a move.
void DropUnfinishedGameMoves(const std::filesystem::path& root);

} // namespace Jadyx
