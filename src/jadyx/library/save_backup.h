// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Save backup on the player's USB drive. Uninstalling the app erases LocalState, and the saves
// with it; a games folder on a USB drive outlives it. The games keep saving to LocalState as
// always (the core needs plain Win32 paths, and the drive is reached through WinRT only), and a
// copy of each game's save is kept in "<games folder>/Jadyx Saves/<program id>" (and, for a save the
// whole console shares, "<program id>-device"):
// - after a game ends, and for every save that changed since its copy when the library opens
//   (the app may have closed before it could copy);
// - before a game starts, a copy comes back when the game has no save here (after a reinstall).
// A save here always wins over its copy: a copy only replaces a missing or empty one.
// Restore, Backup and AdoptIfItHasSaves block on WinRT: never from the UI thread. Targets,
// Selected, Select and the catch-up's start and stop are fine there.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "jadyx/library/save_fingerprint.h"

namespace Jadyx::SaveBackup {

/// The folder on the drive, inside the games folder, that holds the copies.
inline constexpr std::wstring_view FolderName = L"Jadyx Saves";

/// The current user's save folder for `application`, the one the game opens; empty when there
/// is no user profile. Reading the profiles makes the default user when there is none.
std::filesystem::path GameSavePath(std::uint64_t application);

/// A games folder the player added, which can hold the copies.
struct Target {
    std::string token;  ///< Its FutureAccessList token (jadyx-games-...).
    std::wstring name;  ///< Its folder name, as the settings show it.
};
/// The games folders the player added, in the order they were added.
std::vector<Target> Targets();
/// The games folder that holds the copies; empty when the backup is off.
std::string Selected();
/// Turns the backup on (a games folder's token) or off (empty), and copies the saves that differ
/// from their copy in the background.
void Select(const std::string& token);
/// After the player adds a games folder: when no backup is on and that folder already holds
/// copies (a reinstall), it becomes the backup's folder.
void AdoptIfItHasSaves(const std::string& token);

/// What the user's and the console's save of `application` hold now; none for a missing one. Works
/// with the backup off.
std::vector<std::optional<Fingerprint>> SaveFingerprints(std::uint64_t application);

/// Before a game starts: when the game has no save here and the drive has a copy, the copy
/// comes back. True when it did.
bool Restore(std::uint64_t application);
/// After a game ends (or its save was replaced): copies its save to the drive when it changed.
void Backup(std::uint64_t application);
/// In the background: copies every save of the current user that differs from its copy.
void StartCatchUp();
/// Waits for the background copy (app exit).
void StopCatchUp();

} // namespace Jadyx::SaveBackup
