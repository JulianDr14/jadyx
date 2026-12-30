// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <functional>
#include <optional>
#include <string_view>
#include <stop_token>
#include <string>
#include <vector>
#include <winrt/Windows.Storage.h>
#include "core/file_sys/vfs/vfs_types.h"
#include "jadyx/library/game_library.h"

namespace Jadyx {
// FutureAccessList is the persisted source catalog. Unavailable tokens remain
// there so reconnecting a USB does not silently forget the user's library.
std::string RememberGameFolder(const winrt::Windows::Storage::StorageFolder& folder);
std::string RememberContentFolder(const winrt::Windows::Storage::StorageFolder& folder);
/// The games in the folders the player added and, with `find_on_drives`, anywhere else on the USB
/// drives that are connected.
LibraryScan ScanExternalGameFolders(std::stop_token stop, bool find_on_drives = false);
FileSys::VirtualFilesystem MakeUwpFilesystem();
struct StorageBrowserEntry { std::string path; std::wstring name; bool folder{}; std::uint64_t size{}; };
std::vector<StorageBrowserEntry> ContentFolderSources();
std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop);
/// The folders in `path`, and the files `keep` accepts (by their UTF-8 name).
std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop,
                                                     const std::function<bool(std::string_view)>& keep);
std::uint64_t StorageFileStamp(std::string_view path);
/// The library identity (jadyx-usb:/<token>/...) of a full host path such as E:\switch\game.nsp,
/// when it lies inside a games folder the player added or on a USB drive the library searches.
/// nullopt otherwise: drive letters are never opened directly.
std::optional<std::string> StoragePathForHostPath(std::wstring_view host_path);
bool ConsumeStorageReadFailure();
/// Drops the folders opened this scan, so the next lookups see a replugged or remounted drive.
void ForgetOpenedFolders();
/// Watches for USB drives connected while the app runs; idempotent.
void WatchRemovableStorage();
/// True once after a drive arrived, for the library to rescan sources that were unavailable.
bool ConsumeRemovableStorageArrival();
// Bounded preflight, run on an MTA worker before starting the guest. Reports
// access/removal errors in the library instead of closing the application.
std::string CheckExternalGame(std::string_view path);
// Opt-in AppContainer gate against a sparse fixture prepared by rom-storage-gate.ps1.
bool RunRomStorageGate(bool restore, const std::function<void(std::string)>& diagnostic);
} // namespace Jadyx
