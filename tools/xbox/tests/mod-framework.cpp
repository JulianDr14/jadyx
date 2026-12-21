// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin loader's parts among the installed mods, ARCropolis' settings, and the conflicts of
// mods for the SD card. Run with run-mod-framework.ps1.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include "jadyx/mods/mod_analysis.h"
#include "jadyx/mods/mod_framework.h"
#include "jadyx/network/report_paths.h"
#include "jadyx/mods/mod_inspect.h"
#include "jadyx/storage/atomic_file.h"

namespace {
using namespace Jadyx::Mods;
namespace fs = std::filesystem;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::exit(1);
    }
}

void Write(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream{path, std::ios::binary} << text;
}
} // namespace

int main() {
    const auto root = fs::temp_directory_path() / "jadyx-mod-framework";
    fs::remove_all(root);
    const std::string title = "0100AAAABBBB0000";
    const auto load = root / "load";
    const auto sd = root / "sdmc";

    // Two mods that replace one game file from differently named folders are in conflict; their
    // own settings are not.
    Write(load / title / "A" / "sdmc" / "ultimate" / "mods" / "Red" / "ui" / "x.bntx", "1");
    Write(load / title / "A" / "sdmc" / "ultimate" / "mods" / "Red" / "config.json", "{}");
    Write(load / title / "B" / "sdmc" / "ultimate" / "mods" / "Blue" / "UI" / "X.bntx", "2");
    Write(load / title / "B" / "sdmc" / "ultimate" / "mods" / "Blue" / "config.json", "{}");
    Write(load / title / "B" / "romfs" / "skyline" / "plugins" / "libb.nro", "nro");
    const auto a = InspectFolder(load / title / "A");
    const auto b = InspectFolder(load / title / "B");
    Check(a.parts == SdCard && b.parts == (SdCard | Plugin), "parts");
    const auto conflicts = FindConflicts({a, b}, {true, true});
    Check(conflicts[0].size() == 1 && conflicts[0][0].files == 1 && conflicts[0][0].wins, "conflict");

    ModRecord first, second, loader;
    first.folder = "A";
    second.folder = "B";
    second.enabled = false;
    Check(NeedsFramework(std::vector<FrameworkMod>{{&first, &a}}), "needs");
    Check(!NeedsFramework(std::vector<FrameworkMod>{{&second, &b}}), "off needs nothing");
    // smashline only for a mod with its own code (a plugin.nro for ARCropolis to load).
    const auto& smashline = FrameworkParts[2];
    Check(smashline.code_mods_only && !FrameworkParts[0].code_mods_only, "smashline is for code");
    Check(NeedsFrameworkPart(std::vector<FrameworkMod>{{&first, &a}}, FrameworkParts[0]) &&
              !NeedsFrameworkPart(std::vector<FrameworkMod>{{&first, &a}}, smashline),
          "skins need no smashline");
    ModRecord moveset;
    moveset.folder = "C";
    ModContents code;
    code.parts = SdCard;
    code.listing = {{"sdmc/ultimate/mods/Mega/Plugin.nro", 10}};
    Check(NeedsFrameworkPart(std::vector<FrameworkMod>{{&first, &a}, {&moveset, &code}}, smashline),
          "a moveset needs smashline");
    moveset.enabled = false;
    Check(!NeedsFrameworkPart(std::vector<FrameworkMod>{{&first, &a}, {&moveset, &code}}, smashline),
          "an off moveset does not");
    // The part is told by its file and size, whoever installed it.
    ModContents loader_files;
    loader_files.parts = ExeFs;
    loader_files.listing = {{"ExeFS/subsdk9", FrameworkParts[0].file_bytes}};
    loader.source = {SourceKind::GitHub, "ozone.zip", 0, 0, "1.0.0"};
    loader.folder = "ozone";
    const std::vector<FrameworkMod> installed{{&first, &a}, {&loader, &loader_files}};
    Check(FindFrameworkPart(installed, FrameworkParts[0]) == 1, "found");
    Check(FindFrameworkPart(installed, FrameworkParts[1]) == std::string::npos, "missing");
    Check(OlderFrameworkPart(installed, FrameworkParts[0]) == "ozone", "older");
    loader.source.version = FrameworkParts[0].version;
    Check(OlderFrameworkPart(installed, FrameworkParts[0]).empty(), "same version");

    Check(!HasPluginLoader(load, sd, title, {}), "no loader");
    Write(load / title / "L" / "exefs" / "subsdk9", "x");
    Check(HasPluginLoader(load, sd, title, {}), "loader");
    Check(!HasPluginLoader(load, sd, title, std::vector<std::string>{"L"}), "loader off");
    Write(sd / "atmosphere" / "contents" / title / "exefs" / "subsdk9", "x");
    Check(HasPluginLoader(load, sd, title, std::vector<std::string>{"L"}), "loader by hand");

    // ozone's crash report: the header every boot writes is no crash.
    Check(!ReportsCrash("") && !ReportsCrash("ozone crash report for this boot\n") &&
              !ReportsCrash("ozone crash report for this boot\r\n\n"),
          "header only");
    Check(ReportsCrash("ozone crash report for this boot\n=== ozone: user exception ===\nPC: 0x1\n"), "crash");

    // File problems in the error reports: the file code's sites, and paths below the app's folder
    // with their full length.
    using namespace Jadyx::ErrorReport;
    Check(IsFileLocation("common/fs/path_util.cpp:240") && IsFileLocation("core\\file_sys\\sd_overlay.cpp:9") &&
              !IsFileLocation("video_core/renderer_d3d12/x.cpp:1"),
          "file sites");
    const std::string app = "Q:\\Users\\user\\LocalState\\jadyx";
    Check(AppRelative("Input path is not valid, path=" + app + "\\load\\Mod", app) ==
              "Input path is not valid, path=<app>\\load\\Mod [39 chars]",
          "path below the app");
    Check(AppRelative("Failed to open the file at path=" + app + "\\a.bin, ec_message=gone", app) ==
              "Failed to open the file at path=<app>\\a.bin [36 chars], ec_message=gone",
          "path then another field");
    Check(AppRelative("nothing here", app) == "nothing here" && Utf16Length("\xc3\xb1" "a") == 2, "no path, utf-16");

    // Settings: complete the first time, the player's own kept later.
    const auto config = sd / "ultimate" / "arcropolis" / "config" / "18446744073709551615" / "7";
    Check(PrepareArcropolis(sd, ~0ull, 7), "settings");
    Check(Jadyx::ReadWholeFile(config / "version") == std::string{FrameworkParts[1].version} &&
              fs::exists(config / "legacy_discovery") && !fs::exists(config / "auto_update") &&
              fs::is_directory(sd / "ultimate" / "mods"), "defaults");
    Write(config / "logging_level", "Debug");
    Write(config / "auto_update", "");
    fs::remove(config / "legacy_discovery");
    Check(PrepareArcropolis(sd, ~0ull, 7), "settings again");
    Check(Jadyx::ReadWholeFile(config / "logging_level") == "Debug" && fs::exists(config / "legacy_discovery") &&
              !fs::exists(config / "auto_update"), "kept and enforced");
    fs::remove_all(root);
    std::puts("PASS: mod framework");
}
