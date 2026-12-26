// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Games folders on the network: a NAS or a PC's shared folder (SMB) and web folders (WebDAV, a plain
// directory listing, or one file's address). They use the same identities as USB folders
// (storage_path.h, jadyx-usb:/<token>/...), with their own token prefix, so the library, updates,
// DLC and mods need no second kind of path. Everything is read-only.
//
// All calls here block on the network: never call them from the UI thread, except
// NetworkSources(), ForgetNetworkSource() and ParseNetworkAddress().

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "core/file_sys/vfs/vfs_types.h"

namespace Jadyx {

inline constexpr std::string_view NetworkTokenPrefix = "jadyx-games-net-";
inline bool IsNetworkToken(std::string_view token) { return token.starts_with(NetworkTokenPrefix); }

struct NetworkAddress {
    enum class Kind : std::uint8_t { Smb, Http };
    Kind kind{};
    std::string host;     ///< With its port, if one was written.
    std::string share;    ///< Smb only.
    std::string folder;   ///< Inside the share, or the decoded path of the web address.
    std::string address;  ///< Canonical, without user or password.
    std::string user, password; ///< Written inside the address (smb://user:password@server/...).
    /// What the player sees: "server/last folder". Never the whole address: a link may hold a key.
    [[nodiscard]] std::string Name() const;
};
/// Accepts smb://server/share/folder, \\server\share, server/share and http(s)://.
std::optional<NetworkAddress> ParseNetworkAddress(std::string_view text);

struct NetworkSource {
    std::string token;
    std::string name;
};
std::vector<NetworkSource> NetworkSources();
/// Connects, lists the folder and saves it; the password goes to the system's credential vault.
/// Returns an error for the player, or an empty string.
std::string AddNetworkSource(NetworkAddress address);
void ForgetNetworkSource(std::string_view token);

/// A failure already worded for the player.
class NetworkStorageError final : public std::runtime_error {
public:
    enum class Kind : std::uint8_t { Unreachable, Refused, Missing, NoRanges, Other };
    NetworkStorageError(Kind kind_, const std::string& text) : std::runtime_error(text), kind{kind_} {}
    Kind kind;
};

struct NetworkItem {
    std::string name;
    bool folder{};
    std::uint64_t size{};
    std::int64_t time{};  ///< Unix seconds of the last change; 0 = unknown.
    std::uint64_t stamp{}; ///< Changes when the file does; never 0 for a file that was found.
};
/// Throws NetworkStorageError.
std::vector<NetworkItem> ListNetworkFolder(std::string_view token, std::string_view relative);
/// The file or folder itself; nullopt when it does not exist. Throws NetworkStorageError.
std::optional<NetworkItem> FindNetworkItem(std::string_view token, std::string_view relative);

FileSys::VirtualFile OpenNetworkFile(std::string_view token, std::string_view relative);
FileSys::VirtualDir OpenNetworkFolder(std::string_view token, std::string_view relative);

/// A game's read failed for good (uwp_rom_storage.cpp): the session closes instead of hanging.
void ReportStorageReadFailure();

} // namespace Jadyx
