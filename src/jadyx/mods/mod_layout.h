// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How the files of an archive become mods. Mod authors pack the same thing many ways: a folder
// with romfs/exefs/cheats, the Atmosphere layout (atmosphere/contents/<title id>/...), Atmosphere's
// exefs_patches/<name>/<build id>.ips, loose .ips or .pchtxt files, the game's own folders with no
// romfs/ around them, or several of these side by side as variants (30 and 60 FPS, one per
// language...). This reads only the list of paths, so it is decided before anything is extracted,
// and the player picks among variants. Saves shipped the same way (a save_data/ folder, or
// known by their files) are found too, and so are plugins shipped alone. Mods for ARCropolis (a
// plugin that puts files into the one game it supports) go to the mod's sdmc/ folder, which the
// guest sees on its SD card; plugins go to romfs/skyline/plugins, where a plugin loader finds them. What cannot work is named, to tell the player why it does not install.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Jadyx::Mods {

/// A file of an archive: its path inside it ('/'-separated) and its size.
struct ArchiveItem {
    std::string path;
    std::uint64_t size{};
};

/// One file to place: from its archive path to its path inside the mod folder.
struct LayoutFile {
    std::string from;
    std::string to;
    std::uint64_t size{};
};

/// One mod found in an archive.
struct ModCandidate {
    std::string name;  ///< Suggested name (UTF-8): the folder the author gave it, or the archive's.
    std::string root;  ///< Its folder inside the archive ("" for the top).
    std::vector<LayoutFile> files;
    std::uint8_t parts{}; ///< ModPart bits.
    std::uint64_t bytes{};
    /// It sits under atmosphere/contents/<id> for another title id than the game's (an update's
    /// or DLC's id, or another game): it may still work, but the player is told.
    bool other_title{};
    /// A save, not a mod: its files go to the root of the game's save, not to load/.
    bool save{};
    /// The archive inside the archive it comes in: 1 for the first; 0 when it is in the archive itself.
    std::size_t inner{};
};

/// What the archive was made for and this game does not have.
enum class ModNeed : std::uint8_t {
    None,
    Skyline,    ///< Plugins (.nro under skyline/plugins) with no loader installed to run them.
    Arcropolis, ///< ARCropolis' mods, for a game other than the one it supports.
    Documents,  ///< Nothing but readmes, pictures and links: the mod itself is not in it.
    PcVersion,  ///< Made for the game's PC version (Windows programs, or files built for it).
};

/// The only game ARCropolis runs in.
inline constexpr std::uint64_t ArcropolisTitle = 0x01006A800016E000;

/// The mods of an archive. Empty when nothing in it is a mod.
struct LayoutPlan {
    std::vector<ModCandidate> candidates;
    ModNeed need{}; ///< Set when the candidates are empty because of it.
};

/// Reads the mods out of `items`. `title_id` is the game's (16 upper-case hex digits), used to
/// flag Atmosphere folders of other titles; `archive_name` names mods the archive leaves unnamed.
/// `romfs_top` (the game's top RomFS folders, lower-cased) finds mods that ship the game's folders
/// with no romfs/ around them; without it their start is guessed from the archive's shape.
/// `has_loader`: the game already has a plugin loader (exefs/subsdk9), so lone plugins install.
LayoutPlan PlanLayout(const std::vector<ArchiveItem>& items, std::string_view title_id,
                      std::string_view archive_name, const std::vector<std::string>& romfs_top = {},
                      bool has_loader = false);

/// Reads an archive PlanLayout found nothing in as loose RomFS files with no folders around them:
/// each goes over the game's file of its name. `romfs_files` are the game's RomFS paths. Names the
/// game has more than once are told apart by the folders they come in. It is all or nothing: with
/// one file (documents aside) whose place is not certain, there is no mod.
LayoutPlan PlanByName(const std::vector<ArchiveItem>& items, std::string_view archive_name,
                      const std::vector<std::string>& romfs_files);

/// A folder name for `name`: no characters Windows refuses, no reserved device names, at most
/// `max_bytes` bytes (cut on a UTF-8 boundary), and none of `taken` (case-insensitive), adding " (2)"...
std::string FolderName(std::string_view name, const std::vector<std::string>& taken, std::size_t max_bytes = 64);

/// True when `path` (an archive path) is safe to write under a folder: relative, no "." or ".."
/// steps, no drive, no alternate data stream, no empty step.
bool SafeRelativePath(std::string_view path);

} // namespace Jadyx::Mods
