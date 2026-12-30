// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Dev Mode's own storage on D: (the size players set in "Manage dev storage"). Everything stays
// in LocalState except the games, updates and DLC a Jadyx Portal upload (or move) sends there,
// which the library lists and deletes next to the internal ones, and the Pulse sessions, which go
// there while it has room. That storage outlives the app but is erased whenever its size changes.

#include <cstdint>
#include <filesystem>
#include <system_error>

namespace Jadyx {

inline const std::filesystem::path& DeveloperFiles() {
    static const std::filesystem::path path{L"D:\\DevelopmentFiles"};
    return path;
}
inline std::filesystem::path DeveloperGames() { return DeveloperFiles() / L"Jadyx" / L"games"; }
inline std::filesystem::path DeveloperTransfers() { return DeveloperFiles() / L"Jadyx" / L"transfers" / L"nsp"; }
/// Updates and DLC uploaded to D:, staged apart from the games' upload so both can be pending.
inline std::filesystem::path DeveloperContentTransfers() { return DeveloperFiles() / L"Jadyx" / L"transfers" / L"content"; }
/// Internal copies of updates/DLC kept on D: (their catalog stays in LocalState).
inline std::filesystem::path DeveloperContent() { return DeveloperFiles() / L"Jadyx" / L"content"; }

/// Dev Mode's storage is present.
inline bool DeveloperStorageAvailable() {
    std::error_code ec;
    return std::filesystem::is_directory(DeveloperFiles(), ec);
}

/// `path` lies under the developer games folder.
inline bool InDeveloperGames(const std::filesystem::path& path) {
    const auto relative = path.lexically_normal().lexically_relative(DeveloperGames());
    return !relative.empty() && relative.is_relative() && *relative.begin() != L"..";
}

/// What an upload leaves free on the volume behind `path`: room for app updates on the developer
/// volume, a margin elsewhere.
inline std::uint64_t StorageReserveFor(const std::filesystem::path& path) {
    const auto& native = path.native();
    const bool developer = native.size() >= 2 && (native[0] == L'D' || native[0] == L'd') && native[1] == L':';
    return developer ? 2ULL << 30 : 64ULL << 20;
}

} // namespace Jadyx
