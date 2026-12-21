// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What mods for ARCropolis need besides themselves: ARCropolis, which puts their files into the
// game, and ozone, the loader that runs it (and any other plugin) inside the game. ARCropolis 4
// dropped Skyline for ozone, which takes its place in the same files. Mods that bring their own
// code (a plugin.nro, such as movesets) also need smashline, which their code calls. None ships
// with the app: the manager downloads the releases below from their authors' pages when a mod needs them, checks
// their SHA-256 and installs them as mods of the game, so they show in the list like the rest.
//
// A newer release is a new entry here once it was tried; never "latest", so every player runs the
// versions that were tried.

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jadyx/mods/mod_model.h"

namespace Jadyx::Mods {

struct FrameworkPart {
    std::string_view key;     ///< Names its download.
    std::string_view name;
    std::string_view version;
    std::string_view archive; ///< The release's file name.
    std::string_view url;
    std::string_view sha256;
    std::uint64_t bytes;
    std::string_view file;    ///< The file that tells it is there, inside a mod's folder (lower case).
    std::uint64_t file_bytes; ///< That file's size in this version.
    bool code_mods_only{};    ///< Needed only when a mod brings its own code (a plugin.nro).
};

inline constexpr FrameworkPart FrameworkParts[] = {
    {"framework-ozone", "ozone", "1.1.3", "ozone.zip",
     "https://github.com/WuBoytH/ozone/releases/download/1.1.3/ozone.zip",
     "d3755916536dcb9432181eb87cf894c84110bb820667c75de2042a0a8e5fa090", 144962, "exefs/subsdk9", 202100},
    {"framework-arcropolis", "ARCropolis", "4.1.4", "release.zip",
     "https://github.com/Raytwo/ARCropolis/releases/download/v4.1.4/release.zip",
     "68231c750b2f19d9aabc0a6d3ef0e8f06923f99ef4330aa4345306b77b75929d", 1456205,
     "romfs/skyline/plugins/libarcropolis.nro", 2068480},
    // A lone .nro, not an archive: installed as a plugin of its own.
    {"framework-smashline", "smashline", "2.0.1", "libsmashline_plugin.nro",
     "https://github.com/HDR-Development/smashline/releases/download/v2.0.1/libsmashline_plugin.nro",
     "2ebbdba8eb7e10167a49e89c4a5a3b9a238a0b2db04c466e0e56927aca4c9068", 364544,
     "romfs/skyline/plugins/libsmashline_plugin.nro", 364544, true},
};

/// An installed mod, as the checks below need it.
struct FrameworkMod {
    const ModRecord* record;
    const ModContents* contents;
};

/// True when a mod that is on needs a loader: it has plugins or files for the SD card. The
/// framework's own parts do not count.
bool NeedsFramework(std::span<const FrameworkMod> mods);

/// True when the mods that are on need `part`: any part when NeedsFramework, and the parts for
/// code only when one of them brings a plugin.nro for ARCropolis to load.
bool NeedsFrameworkPart(std::span<const FrameworkMod> mods, const FrameworkPart& part);

/// The index of the installed mod that holds `part` in its version, or npos.
std::size_t FindFrameworkPart(std::span<const FrameworkMod> mods, const FrameworkPart& part);

/// The folder of an older `part` the manager installed, which a new download replaces; or empty.
std::string OlderFrameworkPart(std::span<const FrameworkMod> mods, const FrameworkPart& part);

/// Whether a game has a plugin loader among its files (a mod that is on, or one copied by hand to
/// the emulated SD card's atmosphere folder). `disabled` names the mods that are off.
bool HasPluginLoader(const std::filesystem::path& load, const std::filesystem::path& sd,
                     const std::string& title_folder, std::span<const std::string> disabled);

/// True when ozone's crash report (`sd:/ultimate/ozone/crash_report.txt`) tells of a crash. ozone
/// rewrites it with a one-line header on every boot and only adds to it on an exception or abort.
bool ReportsCrash(std::string_view report);

/// Writes ARCropolis' settings for a user before the game starts, under its config folder
/// `<sd>/ultimate/arcropolis/config`. First time: its defaults. Always: every mod in its folder is
/// on (`legacy_discovery`; the manager is what turns mods on and off) and it does not update
/// itself, which would leave a second copy on the SD card. False when they could not be written.
bool PrepareArcropolis(const std::filesystem::path& sd, std::uint64_t user_low, std::uint64_t user_high);

} // namespace Jadyx::Mods
