// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build with src/jadyx/mods/{mod_installer,mod_archive,mod_layout,mod_manifest}.cpp, libarchive's
// reader (externals/libarchive) and nlohmann_json's include folder.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <iterator>
#include "common/fs/path_util.h"
#include "jadyx/mods/mod_installer.h"
#include "stored_zip.h"

namespace {
using namespace Jadyx::Mods;
namespace fs = std::filesystem;

constexpr std::uint64_t Title = 0x0100AAAABBBB0000;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::abort();
    }
}
} // namespace

int main() {
    const auto root = fs::temp_directory_path() / "eden-mod-installer";
    fs::remove_all(root);
    const ModPaths paths{root / "load", root / "mods", root / "nand"};
    const auto title = paths.load / "0100AAAABBBB0000";
    Check(TitleFolder(Title) == "0100AAAABBBB0000", "title folder");

    // A hand-copied mod is adopted; leftovers of a cut install are cleared.
    // Folders another page owns (the online cheats') are neither listed nor taken.
    fs::create_directories(title / "Manual" / "romfs");
    fs::create_directories(title / "Online cheats" / "cheats");
    fs::create_directories(paths.data / "staging" / "0100AAAABBBB0000" / "cut");
    ModLibrary library{paths, Title, {"Online cheats"}};
    auto mods = library.Load(1);
    Check(mods.size() == 1 && mods[0].folder == "Manual" && mods[0].source.kind == SourceKind::Local, "adopt");
    Check(!fs::exists(paths.data / "staging" / "0100AAAABBBB0000"), "staging cleared");
    Check(fs::exists(paths.data / "0100AAAABBBB0000.json"), "manifest saved");

    // Two variants of one archive become two mods, newest first, in their own folders.
    auto volumes = TestArchives::Volumes(TestArchives::StoredZip({
        {"30fps/romfs/a.bin", "aaa"}, {"60fps/romfs/a.bin", "bbbbbb"}, {"Manual/romfs/x", "c"}}));
    const auto listing = ListArchive(volumes);
    Check(listing.error == ArchiveError::None, "list");
    const auto plan = PlanLayout(listing.items, TitleFolder(Title), "fps.zip");
    Check(plan.candidates.size() == 3, "three candidates");
    ModSource source{SourceKind::Archive, "fps.zip"};
    std::size_t done = 0;
    std::string detail;
    std::uint64_t last_progress = 0;
    const auto error = library.Install(volumes, plan.candidates, source, mods, 2, {},
                                       [&](std::uint64_t d, std::uint64_t) { last_progress = d; }, done, detail);
    Check(error == ModError::None && done == 3, "install");
    Check(last_progress == 10, "progress reaches the total");
    Check(mods.size() == 4 && mods[0].folder == "Manual (2)" && mods[1].folder == "60fps" &&
              mods[2].folder == "30fps" && mods[3].folder == "Manual",
          "order and unique names");
    Check(fs::file_size(title / "60fps" / "romfs" / "a.bin") == 6, "files in place");
    Check(mods[1].source.archive == "fps.zip" && mods[1].installed == 2, "record");

    // The manifest on disk matches, and reloading keeps it.
    ModLibrary again{paths, Title, {"Online cheats"}};
    Check(again.Load(3) == mods, "reload");

    // Uninstall: folder and record go.
    Check(library.Remove(mods, "30fps") == ModError::None, "remove");
    Check(!fs::exists(title / "30fps") && mods.size() == 3, "removed");
    Check(library.Remove(mods, "nothing") == ModError::None && mods.size() == 3, "remove unknown");

    // An update takes the old mod's place and state, and the old one goes. Here "Manual (2)" (on
    // top) replaces "Manual" (last, turned off).
    mods.back().enabled = false;
    Check(library.Replace(mods, "Manual", "Manual (2)") == ModError::None, "replace");
    Check(mods.size() == 2 && mods[0].folder == "60fps" && mods[1].folder == "Manual (2)" && !mods[1].enabled,
          "replacement in the old place, off like it");
    Check(!fs::exists(title / "Manual") && fs::exists(title / "Manual (2)"), "old version uninstalled");
    Check(library.Replace(mods, "missing", "60fps") == ModError::None && mods.size() == 2, "replace unknown");

    // A folder deleted by hand drops from the list on the next load.
    fs::remove_all(title / "Manual (2)");
    mods = library.Load(4);
    Check(mods.size() == 1, "vanished folder");

    // A long name gets a short folder, so the mod's own deep folders fit under Windows' 260
    // characters; the list keeps the whole name.
    auto long_volumes = TestArchives::Volumes(TestArchives::StoredZip({
        {"Crash Bandicoot - Definitive Edition/romfs/a.bin", "a"}}));
    const auto long_plan = PlanLayout(ListArchive(long_volumes).items, TitleFolder(Title), "long.zip");
    Check(long_plan.candidates.size() == 1, "long plan");
    Check(library.Install(long_volumes, long_plan.candidates, source, mods, 5, {}, {}, done, detail) == ModError::None,
          "long install");
    Check(mods[0].folder == "Crash Bandicoot" && mods[0].name == "Crash Bandicoot - Definitive Edition" &&
              fs::exists(title / "Crash Bandicoot" / "romfs" / "a.bin"),
          "short folder");
    // An older version's long folder is renamed on the next load, and stays renamed.
    fs::create_directories(title / "Crash Bandicoot - Definitive Edition (old)" / "romfs");
    mods = library.Load(6);
    const auto old = std::find_if(mods.begin(), mods.end(), [](const ModRecord& mod) {
        return mod.name == "Crash Bandicoot - Definitive Edition (old)";
    });
    Check(old != mods.end() && old->folder == "Crash Bandicoot (2)" && fs::exists(title / "Crash Bandicoot (2)") &&
              !fs::exists(title / "Crash Bandicoot - Definitive Edition (old)"),
          "long folder shortened");
    Check(library.Load(7) == mods, "shortening is stable");

    // The same file installed twice: one copy stays, the newer, where the older was and off like it.
    const auto copies = [&] {
        return std::count_if(mods.begin(), mods.end(), [](const ModRecord& mod) {
            return mod.name == "Crash Bandicoot - Definitive Edition";
        });
    };
    const auto first_copy = std::find_if(mods.begin(), mods.end(), [](const ModRecord& mod) {
        return mod.name == "Crash Bandicoot - Definitive Edition";
    });
    first_copy->enabled = false;
    const auto first_place = first_copy - mods.begin();
    Check(library.Save(mods), "save before the copy");
    Check(library.Install(long_volumes, long_plan.candidates, source, mods, 9, {}, {}, done, detail) == ModError::None &&
              copies() == 2,
          "second copy");
    mods = library.Load(10);
    const auto kept = std::find_if(mods.begin(), mods.end(), [](const ModRecord& mod) {
        return mod.name == "Crash Bandicoot - Definitive Edition";
    });
    Check(copies() == 1 && kept->installed == 9 && !kept->enabled && kept - mods.begin() == first_place,
          "one copy kept");
    // The older copy's folder is gone: one folder per mod (and the online cheats').
    Check(fs::exists(title / kept->folder) &&
              std::distance(fs::directory_iterator{title}, fs::directory_iterator{}) ==
                  static_cast<std::ptrdiff_t>(mods.size() + 1),
          "older copy deleted");
    const auto other_version = [&] {
        auto changed = source;
        changed.version = "2";
        return changed;
    }();
    Check(library.Install(long_volumes, long_plan.candidates, other_version, mods, 11, {}, {}, done, detail) ==
                  ModError::None,
          "other version");
    mods = library.Load(12);
    Check(copies() == 2, "another version is not a copy");
    const auto staging = paths.data / "staging" / "0100AAAABBBB0000";
    Check(!fs::exists(staging) || fs::is_empty(staging), "staging left empty");

    // A mod whose own folders go past Windows' 260 characters installs and uninstalls whole.
    std::string deep_dir;
    for (int i = 0; i < 6; ++i) deep_dir += std::string(40, static_cast<char>('a' + i)) + '/';
    auto deep_volumes = TestArchives::Volumes(TestArchives::StoredZip({{"Deep/romfs/" + deep_dir + "x.bin", "z"}}));
    const auto deep_plan = PlanLayout(ListArchive(deep_volumes).items, TitleFolder(Title), "deep.zip");
    Check(deep_plan.candidates.size() == 1, "deep plan");
    mods = library.Load(13);
    Check(library.Install(deep_volumes, deep_plan.candidates, source, mods, 13, {}, {}, done, detail) == ModError::None,
          "deep install");
    const auto deep_file = title / mods[0].folder / "romfs" / std::filesystem::path{deep_dir} / "x.bin";
    Check(deep_file.native().size() > 260 && fs::exists(Common::FS::HostPath(deep_file)), "deep file in place");
    const auto deep_folder = mods[0].folder;
    Check(library.Remove(mods, deep_folder) == ModError::None && !fs::exists(title / deep_folder), "deep uninstall");

    // A plugin that is one file, not an archive, becomes a mod of its own.
    const auto lone = root / "libz.nro";
    std::ofstream{lone, std::ios::binary} << "NRO0";
    ModCandidate plugin;
    plugin.name = "smashline 2.0.1";
    plugin.files = {{"libz.nro", "romfs/skyline/plugins/libz.nro", 4}};
    mods = library.Load(8);
    const ModSource lone_source{SourceKind::GitHub, "libz.nro"};
    Check(library.InstallFile(lone, plugin, lone_source, mods, 8, detail) == ModError::None, "lone plugin");
    Check(mods[0].name == "smashline 2.0.1" && mods[0].source.archive == "libz.nro" &&
              fs::file_size(title / mods[0].folder / "romfs" / "skyline" / "plugins" / "libz.nro") == 4,
          "lone plugin in place");
    plugin.files[0].to = "../escape.nro";
    Check(library.InstallFile(lone, plugin, lone_source, mods, 8, detail) == ModError::NotAMod, "lone plugin path");

    // A save goes over the save of the profile that played last, keeping the files it does not
    // bring; the save as it was is backed up first. A game with no save has nowhere to put one.
    auto save_volumes = TestArchives::Volumes(TestArchives::StoredZip({{"save_data/system_data.bin", "new"}}));
    const auto save_plan = PlanLayout(ListArchive(save_volumes).items, TitleFolder(Title), "save.zip");
    Check(save_plan.candidates.size() == 1 && save_plan.candidates[0].save, "save plan");
    Check(library.InstallSave(save_volumes, save_plan.candidates[0], {}, {}, detail) == ModError::NoSave, "no save");
    const auto users = paths.saves / "user" / "save" / "0000000000000000";
    const auto old_save = users / "00000000000000000000000000000001" / "0100AAAABBBB0000";
    const auto played = users / "00000000000000000000000000000002" / "0100AAAABBBB0000";
    fs::create_directories(old_save);
    fs::create_directories(played);
    std::ofstream{played / "system_data.bin"} << "old";
    std::ofstream{played / "options.bin"} << "kept";
    fs::last_write_time(old_save, fs::last_write_time(played) - std::chrono::hours{1});
    Check(library.SaveFolder() == played, "last played save");
    Check(library.InstallSave(save_volumes, save_plan.candidates[0], {}, {}, detail) == ModError::None, "save");
    const auto read = [](const fs::path& file) {
        std::ifstream in{file};
        return std::string{std::istreambuf_iterator<char>{in}, {}};
    };
    Check(read(played / "system_data.bin") == "new" && read(played / "options.bin") == "kept", "save in place");
    const auto backups = paths.data / "save-backups" / "0100AAAABBBB0000";
    Check(fs::exists(backups) && read(fs::directory_iterator{backups}->path() / "system_data.bin") == "old",
          "save backed up");

    fs::remove_all(root);
    std::puts("mod-installer PASS");
}
