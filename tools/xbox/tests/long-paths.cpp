// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Paths past Windows' 260 characters through common/fs (HostPath): mods bring deep folders, and the
// emulated SD card puts them under LocalState. Run with run-mod-framework.ps1.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"

namespace {
namespace fs = std::filesystem;
using namespace Common::FS;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::abort();
    }
}
} // namespace

int main() {
    const auto root = fs::temp_directory_path() / "eden-long-paths";
    std::error_code ec;
    fs::remove_all(HostPath(root, true), ec);

    // Short paths are left alone; long drive paths get the prefix, and lose it again.
    Check(HostPath(root) == root && !IsHostPath(root), "short path unchanged");
    auto deep = root;
    for (int i = 0; i < 7; ++i) deep /= std::string(40, static_cast<char>('a' + i));
    Check(deep.native().size() > 300, "deep enough");
    const auto host = HostPath(deep);
    Check(IsHostPath(host) && PlainPath(host) == deep.lexically_normal().make_preferred(), "prefix round trip");
    Check(HostPath(host) == host, "prefix once");
    Check(HostPath(fs::path{"relative/" + std::string(300, 'r')}) == fs::path{"relative/" + std::string(300, 'r')},
          "relative paths unchanged");
    Check(ValidatePath(deep), "long path is valid");

    // The emulator's file functions work past 260 characters.
    Check(CreateDirs(deep) && IsDir(deep), "create deep folders");
    const auto file = deep / "file.bin";
    Check(WriteStringToFile(file, FileType::BinaryFile, "hello") == 5, "write deep file");
    Check(Exists(file) && IsFile(file) && GetSize(file) == 5, "deep file seen");
    Check(ReadStringFromFile(file, FileType::BinaryFile) == "hello", "read deep file");
    {
        IOFile io{file, FileAccessMode::Read, FileType::BinaryFile};
        Check(io.IsOpen() && io.GetSize() == 5, "open deep file");
    }

    // Listings hand out plain paths, which work again in every function.
    std::vector<fs::path> listed;
    IterateDirEntries(deep, [&](const fs::directory_entry& entry) {
        listed.push_back(entry.path());
        return true;
    }, DirEntryFilter::File);
    Check(listed.size() == 1 && !IsHostPath(listed[0]) && listed[0] == file.lexically_normal().make_preferred(),
          "listing gives the plain path");
    listed.clear();
    IterateDirEntriesRecursively(root, [&](const fs::directory_entry& entry) {
        listed.push_back(entry.path());
        return true;
    }, DirEntryFilter::File);
    Check(listed.size() == 1 && !IsHostPath(listed[0]) && GetSize(listed[0]) == 5, "recursive listing");

    const auto moved = deep / "moved.bin";
    Check(RenameFile(file, moved) && !Exists(file) && Exists(moved), "rename deep file");
    Check(RemoveFile(moved) && !Exists(moved), "remove deep file");
    Check(RemoveDirRecursively(root) && !Exists(root), "remove deep tree");
    std::puts("long-paths PASS");
}
