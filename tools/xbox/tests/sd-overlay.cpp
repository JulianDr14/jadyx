// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The emulated SD card with mods on top (core/file_sys/sd_overlay.h), over real folders as the
// emulator opens them: the card read-write, the mods read-only. Run with run-mod-framework.ps1.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include "core/file_sys/fs_filesystem.h"
#include "core/file_sys/sd_overlay.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"

namespace {
namespace fs = std::filesystem;
using namespace FileSys;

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

std::string Read(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

std::string Text(const VirtualFile& file) {
    if (!file) return "<none>";
    const auto bytes = file->ReadAllBytes();
    return {bytes.begin(), bytes.end()};
}

template <typename T>
std::vector<std::string> Names(const std::vector<T>& entries) {
    std::vector<std::string> names;
    for (const auto& entry : entries) names.push_back(entry->GetName());
    std::sort(names.begin(), names.end());
    return names;
}
} // namespace

int main() {
    using V = std::vector<std::string>;
    const auto root = fs::temp_directory_path() / "jadyx-sd-overlay";
    fs::remove_all(root);
    const auto card = root / "card", one = root / "one", two = root / "two";
    Write(card / "own.txt", "card");
    Write(card / "ultimate" / "mods" / "Hand" / "ui" / "hand.bntx", "hand");
    Write(one / "ultimate" / "mods" / "Red" / "ui" / "x.bntx", "red");
    Write(one / "ultimate" / "mods" / "Red" / "ui" / "hand.bntx", "red");
    Write(one / "ultimate" / "mods" / "Red" / "config.json", "red");
    Write(one / "ultimate" / "plugin" / "settings.toml", "default");
    Write(two / "ultimate" / "mods" / "Blue" / "UI" / "X.bntx", "blue");
    Write(two / "ultimate" / "mods" / "Blue" / "ui" / "y.bntx", "blue");
    Write(two / "ultimate" / "mods" / "Blue" / "config.json", "blue");
    Write(two / "ultimate" / "mods" / "Blue" / "ui" / "m.prcx", "blue");
    Write(one / "ultimate" / "mods" / "Red" / "ui" / "m.prcx", "red");

    RealVfsFilesystem vfs;
    const auto open = [&](const fs::path& path, OpenMode mode) { return vfs.OpenDirectory(path.string(), mode); };
    const auto sd = open(card, OpenMode::ReadWrite);
    Check(MakeSdOverlay(sd, {}) == sd, "no mods, no overlay");
    const auto dir = MakeSdOverlay(sd, {open(one, OpenMode::Read), open(two, OpenMode::Read)});

    Check(Text(dir->GetFileRelative("own.txt")) == "card", "card file");
    Check(Names(dir->GetDirectoryRelative("ultimate/mods")->GetSubdirectories()) == V{"Blue", "Hand", "Red"}, "merged");
    Check(Text(dir->GetFileRelative("/ultimate/mods/Red/ui/x.bntx")) == "red", "mod file");
    // One mod keeps each game file: the most important, after what is on the card by hand.
    Check(!dir->GetFileRelative("ultimate/mods/Blue/ui/x.bntx"), "loser hidden");
    Check(!dir->GetFileRelative("ultimate/mods/Red/ui/hand.bntx"), "card wins");
    Check(Names(dir->GetDirectoryRelative("ultimate/mods/Blue/ui")->GetFiles()) == V{"m.prcx", "y.bntx"}, "listed once");
    Check(Text(dir->GetFileRelative("ultimate/mods/Blue/config.json")) == "blue" &&
              Text(dir->GetFileRelative("ultimate/mods/Red/ui/m.prcx")) == "red", "own files stay");
    Check(!dir->GetDirectoryRelative("ultimate/none") && !dir->GetFileRelative("ultimate/none.txt"), "missing");

    // New files go to the card, with folders only a mod had.
    auto created = dir->GetDirectoryRelative("ultimate/plugin")->CreateFile("new.txt");
    Check(created && created->Resize(3) && created->Write(reinterpret_cast<const u8*>("abc"), 3, 0) == 3, "create");
    Check(fs::exists(card / "ultimate" / "plugin" / "new.txt"), "created on the card");
    Check(created->CommitForCheckpoint() && Read(card / "ultimate" / "plugin" / "new.txt") == "abc", "written to the card");
    Check(dir->CreateSubdirectory("a/b") != nullptr && fs::is_directory(card / "a" / "b"), "folders");
    // A mod's file opened for writing: the guest gets its own copy, the mod stays as it was.
    Check(!dir->CopyForWriting("own.txt") && !sd->CopyForWriting("own.txt"), "already on the card");
    auto copy = dir->CopyForWriting("ultimate/plugin/settings.toml");
    Check(copy && copy->IsWritable() && Text(copy) == "default", "copied");
    Check(copy->Write(reinterpret_cast<const u8*>("changed"), 7, 0) == 7, "written");
    copy.reset();
    Check(Text(dir->GetFileRelative("ultimate/plugin/settings.toml")) == "changed" &&
              Read(one / "ultimate" / "plugin" / "settings.toml") == "default", "mod untouched");
    // Deleting reaches the card only.
    Check(!dir->DeleteFile("ultimate/mods/Red/ui/x.bntx") && fs::exists(one / "ultimate" / "mods" / "Red" / "ui" / "x.bntx"),
          "mod files are not deleted");
    created.reset(); // Windows does not delete an open file.
    Check(dir->DeleteFile("ultimate/plugin/new.txt") && !fs::exists(card / "ultimate" / "plugin" / "new.txt"), "delete");
    // Nothing outside the card is created or deleted.
    Check(!dir->CreateFile("../out.txt") && !dir->CreateSubdirectory("a/../../out") && !fs::exists(root / "out.txt") &&
              !fs::exists(root / "out"), "no creating outside");
    Check(!dir->DeleteSubdirectoryRecursive("../one") && !dir->CleanSubdirectoryRecursive("../one") && fs::exists(one),
          "no deleting outside");
    std::puts("PASS: sd overlay");
}
