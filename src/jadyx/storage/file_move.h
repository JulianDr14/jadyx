// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Moves files between volumes (LocalState and Dev Mode's storage on D:), where a rename cannot.
// The originals are deleted only once every copy has been written, read back and put in place, so
// a cut at any moment leaves the originals, or both, but never neither.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <stop_token>
#include <string>

namespace Jadyx {

struct FileMove {
    std::filesystem::path from, to;
};

/// The extension of a copy in progress: no scan lists it, and DropUnfinishedMoves deletes it.
inline constexpr wchar_t UnfinishedMove[] = L".moving";

/// Copies every file, checks each copy against what was read, then calls `placed` and deletes the
/// originals. `reserve` is left free on the destination. `placed` runs with both the originals and
/// the copies on disk: false (or a throw) undoes the move. `progress` hears the bytes copied and
/// checked, so its total is twice the size. Returns an error word, empty on success: "missing",
/// "exists" (the destination has that file), "space", "disk" or "interrupted"; the originals are
/// then untouched, except for "original", when all are in place but an original stayed too.
std::string MoveFiles(std::span<const FileMove> moves, std::uint64_t reserve, std::stop_token stop,
                      const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                      const std::function<bool()>& placed);

/// Deletes the copies a closed or crashed app left half way under `folder`.
void DropUnfinishedMoves(const std::filesystem::path& folder);

} // namespace Jadyx
