// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/mods/game_romfs.h"

#include <algorithm>
#include <memory>

#include <winrt/base.h>

#include "common/logging.h"
#include "core/core.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "jadyx/storage/atomic_file.h"
#include "jadyx/storage/uwp_file_manager.h"
#include "jadyx/storage/uwp_rom_storage.h"

namespace Jadyx::Mods {
namespace {

std::string Lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return text;
}

/// Hands the root of the game's RomFS to `read`, while what it is read through is alive; does
/// nothing when it cannot be read.
template <typename Read>
void WithRomFs(const std::string& game_path, Read read) try {
    if (!HasUsableHeaderKey()) return;
    // As the library reads titles: a system for the loader's file services, never initialized.
    Core::System system;
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    system.SetFilesystem(MakeUwpFilesystem());
    system.GetFileSystemController().CreateFactories(*system.GetFilesystem());
    const auto file = system.GetFilesystem()->OpenFile(game_path, FileSys::OpenMode::Read);
    if (!file) return;
    const auto loader = Loader::GetLoader(system, file);
    FileSys::VirtualFile romfs;
    if (!loader || loader->ReadRomFS(romfs) != Loader::ResultStatus::Success || !romfs) return;
    if (const auto root = FileSys::ExtractRomFS(romfs)) read(root);
} catch (const std::exception& error) {
    LOG_WARNING(Frontend, "Mods: cannot read the game's RomFS: {}", error.what());
} catch (const winrt::hresult_error& error) {
    LOG_WARNING(Frontend, "Mods: cannot read the game's RomFS: {:08X}", static_cast<std::uint32_t>(error.code()));
}

void AddFiles(const FileSys::VirtualDir& folder, const std::string& prefix, std::vector<std::string>& files) {
    for (const auto& file : folder->GetFiles()) files.push_back(prefix + file->GetName());
    for (const auto& inner : folder->GetSubdirectories()) AddFiles(inner, prefix + inner->GetName() + '/', files);
}

} // namespace

std::vector<std::string> GameRomFsTop(const std::string& game_path, const std::filesystem::path& cache) {
    if (const auto kept = ReadWholeFile(cache)) {
        std::vector<std::string> top;
        std::size_t start = 0;
        while (start < kept->size()) {
            const auto end = std::min(kept->find('\n', start), kept->size());
            if (end > start) top.push_back(kept->substr(start, end - start));
            start = end + 1;
        }
        return top;
    }
    std::vector<std::string> top;
    WithRomFs(game_path, [&](const FileSys::VirtualDir& root) {
        for (const auto& folder : root->GetSubdirectories()) top.push_back(Lowered(folder->GetName()));
    });
    LOG_INFO(Frontend, "Mods: the game's RomFS has {} top folders", top.size());
    if (!top.empty()) {
        std::string text;
        for (const auto& name : top) text += name + '\n';
        std::error_code ec;
        std::filesystem::create_directories(cache.parent_path(), ec);
        WriteFileAtomically(cache, text);
    }
    return top;
}

std::vector<std::string> GameRomFsFiles(const std::string& game_path) {
    std::vector<std::string> files;
    WithRomFs(game_path, [&](const FileSys::VirtualDir& root) { AddFiles(root, {}, files); });
    LOG_INFO(Frontend, "Mods: the game's RomFS has {} files", files.size());
    return files;
}

} // namespace Jadyx::Mods
