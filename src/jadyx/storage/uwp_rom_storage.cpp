// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/uwp_rom_storage.h"
#include "jadyx/storage/network_source.h"
#include "jadyx/storage/storage_path.h"
#include "jadyx/i18n/localization.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <windows.h>
#include <objbase.h>
#include <fileapifromapp.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.AccessCache.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Storage.Search.h>
#include <winrt/Windows.Storage.FileProperties.h>
#include "common/fs/path_util.h"
#include "common/host_stalls.h"
#include "common/logging.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/nro.h"
#include "jadyx/app/boot_diag.h"
#include "jadyx/library/library_cache.h"

namespace Jadyx {
namespace {
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Streams;
using winrt::Windows::Storage::AccessCache::StorageApplicationPermissions;
constexpr unsigned PageSize = 64;
constexpr unsigned MaxSources = 16;
constexpr unsigned MaxEntries = 10000;
std::atomic<bool> storage_read_failure{};
// Why this thread's last external open failed: a file the drive's permissions refuse is not a
// missing drive, and connecting it again does not help.
thread_local winrt::hresult last_open_error{S_OK};
constexpr unsigned ReadChunk = 1024 * 1024;

void EnsureStorageApartment() {
    // Core filesystem workers are ordinary std::threads. Initialize their MTA
    // lazily, once per thread; never block a picker/UI STA on a WinRT .get().
    struct Apartment {
        Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
        ~Apartment() { winrt::uninit_apartment(); }
    };
    thread_local Apartment apartment;
}

std::string ErrorText(const winrt::hresult_error& e) {
    return I18n::ToUtf8(I18n::Format(I18n::Text::StorageUnavailable, {e.message()}));
}
void AddError(LibraryScan& scan, std::string_view error) {
    // Bound diagnostic/UI text even if every source is unavailable.
    if (scan.error.size() < 1500) {
        if (!scan.error.empty()) scan.error += " | ";
        scan.error += error;
    }
}
// Opening a saved folder. Right after sign-in or a resume, Windows can answer "file not found" for
// a USB folder whose grant is fine: the drive is still mounting. Each attempt also tries the path
// the folder was added from (removableStorage) and renews the grant from it. Such errors are retried
// for one shared grace period after launch or a drive arrival, so a drive that is really gone costs
// a few seconds once, not per folder. Opened folders are kept until the next scan, so every file a
// game opens does not go through the access list again.
constexpr auto SourceWait = std::chrono::seconds{8};
constexpr auto SourceRetry = std::chrono::milliseconds{500};
constexpr auto DriveSearchTime = std::chrono::seconds{10}; ///< All the drives of one scan together.
std::mutex source_mutex;
std::map<std::wstring, StorageFolder> source_folders;
std::optional<std::chrono::steady_clock::time_point> source_grace_end;

bool TransientStorageError(winrt::hresult code) {
    switch (static_cast<std::uint32_t>(code.value)) {
    case 0x80070002: // ERROR_FILE_NOT_FOUND
    case 0x80070003: // ERROR_PATH_NOT_FOUND
    case 0x80070015: // ERROR_NOT_READY
    case 0x80070037: // ERROR_DEV_NOT_EXIST
    case 0x8007045D: // ERROR_IO_DEVICE
    case 0x800701B1: // ERROR_NO_SUCH_DEVICE
        return true;
    default:
        return false;
    }
}
// Test hook: a file named rom_storage_fault_fal in the config folder makes every access-list lookup
// fail as a missing drive would, so the path fallback can be checked on the console at will.
bool AccessListFaultInjected() {
    static const bool injected = [] {
        std::error_code ec;
        return std::filesystem::exists(
            Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "rom_storage_fault_fal", ec);
    }();
    return injected;
}
std::string HresultText(const winrt::hresult_error& e) {
    char code[16];
    std::snprintf(code, sizeof(code), "%08X", static_cast<std::uint32_t>(e.code().value));
    return std::string{code} + " " + winrt::to_string(e.message());
}
std::wstring SourceAddedPath(const AccessCache::StorageItemAccessList& list, const winrt::hstring& token) {
    for (const auto& entry : list.Entries())
        if (entry.Token == token) return std::wstring{entry.Metadata};
    return {};
}
// The folder a source was added from, opened without its grant. By path first; if the broker refuses
// a path, through the removable drive whose root it starts with.
StorageFolder OpenAddedPath(const std::wstring& added) {
    try {
        return StorageFolder::GetFolderFromPathAsync(added).get();
    } catch (const winrt::hresult_error&) {
        const std::filesystem::path path{added};
        const auto root = path.root_path().wstring();
        if (root.empty()) throw;
        for (const auto& drive : KnownFolders::RemovableDevices().GetFoldersAsync().get()) {
            if (_wcsicmp(drive.Path().c_str(), root.c_str()) != 0) continue;
            auto folder = drive;
            for (const auto& part : path.relative_path())
                if (!part.empty()) folder = folder.GetFolderAsync(part.wstring()).get();
            return folder;
        }
        throw;
    }
}
StorageFolder OpenSource(const winrt::hstring& token) {
    const std::wstring key{token};
    std::chrono::steady_clock::time_point deadline;
    {
        std::scoped_lock lock{source_mutex};
        if (const auto found = source_folders.find(key); found != source_folders.end()) return found->second;
        if (!source_grace_end) source_grace_end = std::chrono::steady_clock::now() + SourceWait;
        deadline = *source_grace_end;
    }
    auto list = StorageApplicationPermissions::FutureAccessList();
    const auto name = winrt::to_string(token);
    const auto path = SourceAddedPath(list, token);
    winrt::hresult_error failure;
    const auto keep = [&](const StorageFolder& folder) {
        std::scoped_lock lock{source_mutex};
        source_folders.insert_or_assign(key, folder);
        return folder;
    };
    for (unsigned attempt = 1;; ++attempt) {
        try {
            if (AccessListFaultInjected())
                throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), L"injected by rom_storage_fault_fal");
            auto folder = list.GetFolderAsync(token).get();
            if (attempt > 1) WriteDiag("storage: " + name + " opened on attempt " + std::to_string(attempt));
            return keep(folder);
        } catch (const winrt::hresult_error& e) {
            failure = e;
            if (attempt == 1)
                WriteDiag("storage: " + name + " (" + winrt::to_string(path) + ") access list failed: " + HresultText(e));
        }
        if (!path.empty()) {
            try {
                auto folder = OpenAddedPath(path);
                list.AddOrReplace(token, folder, path);
                WriteDiag("storage: " + name + " reopened from " + winrt::to_string(path) +
                          " on attempt " + std::to_string(attempt) + "; access renewed");
                return keep(folder);
            } catch (const winrt::hresult_error& e) {
                if (attempt == 1) WriteDiag("storage: " + name + " path fallback failed: " + HresultText(e));
            }
        }
        if (!TransientStorageError(failure.code()) || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(SourceRetry);
    }
    WriteDiag("storage: " + name + " unavailable: " + HresultText(failure));
    throw failure;
}

StorageFolder ResolveFolder(const StoragePath& path, std::string_view relative) {
    auto folder = OpenSource(winrt::to_hstring(path.token));
    while (!relative.empty()) {
        const auto slash = relative.find('/');
        folder = folder.GetFolderAsync(winrt::to_hstring(relative.substr(0, slash))).get();
        if (slash == std::string_view::npos) break;
        relative.remove_prefix(slash + 1);
    }
    return folder;
}

class StorageDirectory;
FileSys::VirtualDir MakeDirectory(StorageFolder folder, std::string path);

class StorageGameFile final : public FileSys::VfsFile {
public:
    StorageGameFile(StorageFile file, FileSys::VirtualDir parent, std::string path,
                    bool force_stream = false)
        : item(std::move(file)), parent(std::move(parent)), path(std::move(path)),
          name(winrt::to_string(item.Name())) {
        if (!force_stream && !item.Path().empty()) {
            handle = CreateFile2FromAppW(item.Path().c_str(), GENERIC_READ, FILE_SHARE_READ,
                                        OPEN_EXISTING, nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                LOG_INFO(Frontend, "ROM storage: direct open failed error={}, trying WinRT: {}",
                         GetLastError(), this->path);
            } else {
                LARGE_INTEGER bytes{};
                if (!GetFileSizeEx(handle, &bytes) || bytes.QuadPart < 0) {
                    CloseHandle(handle);
                    handle = INVALID_HANDLE_VALUE;
                } else size = static_cast<size_t>(bytes.QuadPart);
            }
        }
        if (handle == INVALID_HANDLE_VALUE) {
            stream = item.OpenReadAsync().get();
            size = static_cast<size_t>(stream.Size());
        }
        LOG_INFO(Frontend, "ROM storage: opened backend={} size={} path={}",
                 handle != INVALID_HANDLE_VALUE ? "FromApp" : "WinRT", size, this->path);
    }
    ~StorageGameFile() override {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        if (stream) { try { stream.Close(); } catch (...) {} }
    }
    std::string GetName() const override { return name; }
    std::string GetFullPath() const override { return path; }
    size_t GetSize() const override { return size; }
    FileSys::VirtualDir GetContainingDirectory() const override { return parent; }
    bool IsReadable() const override { return true; }
    bool IsDirect() const { return handle != INVALID_HANDLE_VALUE; }
    bool IsWritable() const override { return false; }
    bool Resize(size_t) override { return false; }
    bool Rename(std::string_view) override { return false; }
    size_t Write(const u8*, size_t, size_t) override { return 0; }
    size_t Read(u8* data, size_t length, size_t offset) const override {
        if (offset >= size || !length || !data) return 0;
        length = std::min(length, size - offset);
        const Common::HostStalls::FileReadTimer read_timer;
        std::scoped_lock lock{mutex}; // Serialize seek+read on this file, not the whole VFS.
        size_t done = 0;
        try {
            if (handle != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER position{};
                position.QuadPart = static_cast<LONGLONG>(offset);
                if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) {
                    LogReadFailure(GetLastError());
                    return 0;
                }
            } else {
                EnsureStorageApartment();
                stream.Seek(offset);
            }
            // At most 1MiB scratch on the brokered route, independent of dump size.
            Buffer buffer{nullptr};
            if (handle == INVALID_HANDLE_VALUE)
                buffer = Buffer{static_cast<unsigned>(std::min<size_t>(ReadChunk, length))};
            while (done < length) {
                const auto count = static_cast<unsigned>(std::min<size_t>(ReadChunk, length - done));
                unsigned received{};
                if (handle != INVALID_HANDLE_VALUE) {
                    DWORD read{};
                    if (!ReadFile(handle, data + done, count, &read, nullptr)) {
                        LogReadFailure(GetLastError());
                        break;
                    }
                    received = read;
                } else {
                    buffer.Length(0);
                    auto result = stream.ReadAsync(buffer, count, InputStreamOptions::None).get();
                    received = result.Length();
                    if (received > count) break;
                    std::memcpy(data + done, result.data(), received);
                }
                done += received;
                if (!received) break;
            }
        } catch (const winrt::hresult_error& e) {
            LogReadFailure(static_cast<unsigned>(e.code().value));
        }
        if (done != length) LogReadFailure(ERROR_READ_FAULT);
        read_timer.Done(done);
        return done;
    }
private:
    void LogReadFailure(unsigned error) const {
        storage_read_failure.store(true);
        if (!failed.exchange(true))
            LOG_ERROR(Frontend, "ROM storage: read failed error={} path={} (USB removed/permission?)",
                      error, path);
    }
    StorageFile item;
    FileSys::VirtualDir parent;
    std::string path, name;
    HANDLE handle{INVALID_HANDLE_VALUE};
    IRandomAccessStreamWithContentType stream{nullptr};
    size_t size{};
    mutable std::mutex mutex;
    mutable std::atomic<bool> failed{};
};

class StorageDirectory final : public FileSys::ReadOnlyVfsDirectory {
public:
    StorageDirectory(StorageFolder folder, std::string path)
        : folder(std::move(folder)), path(std::move(path)), name(winrt::to_string(this->folder.Name())) {}
    std::string GetName() const override { return name; }
    std::string GetFullPath() const override { return path; }
    FileSys::VirtualDir GetParentDirectory() const override {
        const auto parsed = ParseStoragePath(path);
        if (!parsed || parsed->relative.empty()) return {};
        const auto slash = parsed->relative.rfind('/');
        const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
        try {
            EnsureStorageApartment();
            return MakeDirectory(ResolveFolder(*parsed, parent), MakeStoragePath(parsed->token, parent));
        }
        catch (const winrt::hresult_error&) { return {}; }
    }
    FileSys::VirtualFile GetFileRelative(std::string_view relative) const override {
        if (relative.empty() || !ValidStorageRelative(relative)) return {};
        try {
            EnsureStorageApartment();
            const auto slash = relative.rfind('/');
            auto containing = folder;
            std::string parent_path = path;
            if (slash != std::string_view::npos) {
                auto directory = GetDirectoryRelative(relative.substr(0, slash));
                if (!directory) return {};
                return directory->GetFile(relative.substr(slash + 1));
            }
            auto file = containing.GetFileAsync(winrt::to_hstring(relative)).get();
            return std::make_shared<StorageGameFile>(file, MakeDirectory(containing, parent_path),
                                                     path + "/" + std::string{relative});
        } catch (const winrt::hresult_error& e) {
            LOG_WARNING(Frontend, "ROM storage: file unavailable {}: {}", path, winrt::to_string(e.message()));
            return {};
        }
    }
    FileSys::VirtualDir GetDirectoryRelative(std::string_view relative) const override {
        if (!ValidStorageRelative(relative)) return {};
        try {
            EnsureStorageApartment();
            auto next = folder;
            auto remaining = relative;
            while (!remaining.empty()) {
                const auto slash = remaining.find('/');
                next = next.GetFolderAsync(winrt::to_hstring(remaining.substr(0, slash))).get();
                if (slash == std::string_view::npos) break;
                remaining.remove_prefix(slash + 1);
            }
            return MakeDirectory(next, path + (relative.empty() ? "" : "/" + std::string{relative}));
        } catch (const winrt::hresult_error&) { return {}; }
    }
    std::vector<FileSys::VirtualFile> GetFiles() const override {
        std::vector<FileSys::VirtualFile> result;
        try {
            EnsureStorageApartment();
            for (unsigned start = 0; start < MaxEntries; start += PageSize) {
                auto files = folder.GetFilesAsync(Search::CommonFileQuery::DefaultQuery, start, PageSize).get();
                for (const auto& file : files)
                    result.push_back(std::make_shared<StorageGameFile>(file, MakeDirectory(folder, path),
                                      path + "/" + winrt::to_string(file.Name())));
                if (files.Size() < PageSize) break;
            }
        } catch (const winrt::hresult_error&) {}
        return result;
    }
    std::vector<FileSys::VirtualDir> GetSubdirectories() const override {
        std::vector<FileSys::VirtualDir> result;
        try {
            EnsureStorageApartment();
            for (unsigned start = 0; start < MaxEntries; start += PageSize) {
                auto folders = folder.GetFoldersAsync(Search::CommonFolderQuery::DefaultQuery, start, PageSize).get();
                for (const auto& child : folders)
                    result.push_back(MakeDirectory(child, path + "/" + winrt::to_string(child.Name())));
                if (folders.Size() < PageSize) break;
            }
        } catch (const winrt::hresult_error&) {}
        return result;
    }
private:
    StorageFolder folder;
    std::string path, name;
};
FileSys::VirtualDir MakeDirectory(StorageFolder folder, std::string path) {
    return std::make_shared<StorageDirectory>(std::move(folder), std::move(path));
}

class UwpFilesystem final : public FileSys::RealVfsFilesystem {
public:
    FileSys::VirtualFile OpenFile(std::string_view path, FileSys::OpenMode mode) override {
        if (!IsStoragePath(path)) return RealVfsFilesystem::OpenFile(path, mode);
        const auto parsed = ParseStoragePath(path);
        if (!parsed || parsed->relative.empty() || mode != FileSys::OpenMode::Read) return {};
        if (IsNetworkToken(parsed->token)) return OpenNetworkFile(parsed->token, parsed->relative);
        try {
            EnsureStorageApartment();
            if (!StorageApplicationPermissions::FutureAccessList().ContainsItem(winrt::to_hstring(parsed->token))) return {};
            const auto slash = parsed->relative.rfind('/');
            const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
            const auto name = slash == std::string::npos ? parsed->relative : parsed->relative.substr(slash + 1);
            auto folder = ResolveFolder(*parsed, parent);
            auto file = folder.GetFileAsync(winrt::to_hstring(name)).get();
            return std::make_shared<StorageGameFile>(file, MakeDirectory(folder, MakeStoragePath(parsed->token, parent)),
                                                     std::string{path});
        } catch (const winrt::hresult_error& e) {
            last_open_error = e.code();
            LOG_ERROR(Frontend, "ROM storage: open failed {}: {}", path, HresultText(e));
            return {};
        }
    }
    FileSys::VirtualDir OpenDirectory(std::string_view path, FileSys::OpenMode mode) override {
        if (!IsStoragePath(path)) return RealVfsFilesystem::OpenDirectory(path, mode);
        const auto parsed = ParseStoragePath(path);
        if (!parsed || mode != FileSys::OpenMode::Read) return {};
        if (IsNetworkToken(parsed->token)) {
            const auto source = OpenNetworkFolder(parsed->token, "");
            return parsed->relative.empty() ? source : source->GetDirectoryRelative(parsed->relative);
        }
        try {
            EnsureStorageApartment();
            return MakeDirectory(ResolveFolder(*parsed, parsed->relative), std::string{path});
        }
        catch (const winrt::hresult_error&) { return {}; }
    }
    FileSys::VfsEntryType GetEntryType(std::string_view path) const override {
        if (!IsStoragePath(path)) return RealVfsFilesystem::GetEntryType(path);
        const auto parsed = ParseStoragePath(path);
        if (!parsed) return FileSys::VfsEntryType::None;
        if (IsNetworkToken(parsed->token)) {
            try {
                const auto item = FindNetworkItem(parsed->token, parsed->relative);
                return !item ? FileSys::VfsEntryType::None :
                       item->folder ? FileSys::VfsEntryType::Directory : FileSys::VfsEntryType::File;
            } catch (const std::exception&) { return FileSys::VfsEntryType::None; }
        }
        try {
            EnsureStorageApartment();
            if (parsed->relative.empty()) {
                ResolveFolder(*parsed, "");
                return FileSys::VfsEntryType::Directory;
            }
            const auto slash = parsed->relative.rfind('/');
            const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
            const auto name = slash == std::string::npos ? parsed->relative : parsed->relative.substr(slash + 1);
            auto item = ResolveFolder(*parsed, parent).TryGetItemAsync(winrt::to_hstring(name)).get();
            if (!item) return FileSys::VfsEntryType::None;
            return item.IsOfType(StorageItemTypes::Folder) ? FileSys::VfsEntryType::Directory : FileSys::VfsEntryType::File;
        } catch (const winrt::hresult_error&) { return FileSys::VfsEntryType::None; }
    }
};

void ScanFolder(StorageFolder folder, const std::string& token, const std::wstring& source,
                std::string relative, unsigned depth, unsigned& visited,
                LibraryScan& scan, std::stop_token stop) {
    for (unsigned start = 0; !stop.stop_requested(); start += PageSize) {
        auto items = folder.GetItemsAsync(start, PageSize).get();
        for (const auto& item : items) {
            if (stop.stop_requested()) return;
            if (++visited > MaxEntries) { scan.limited = true; return; }
            const auto name = winrt::to_string(item.Name());
            const auto child = relative.empty() ? name : relative + "/" + name;
            if (!ValidStorageRelative(child)) continue;
            if (item.IsOfType(StorageItemTypes::Folder)) {
                if (depth < 4) {
                    try { ScanFolder(item.as<StorageFolder>(), token, source, child, depth + 1, visited, scan, stop); }
                    catch (const winrt::hresult_error& e) { AddError(scan, ErrorText(e)); }
                }
            } else {
                const auto p = std::filesystem::path{winrt::to_hstring(child).c_str()};
                auto ext = p.extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (!IsGameExtension(ext)) continue;
                LibraryEntry entry{p, p.stem().wstring()};
                entry.launch_path = MakeStoragePath(token, child);
                entry.source_name = source;
                // Enumerated items carry their dates: no extra call per file.
                try { entry.added = static_cast<std::int64_t>(winrt::clock::to_time_t(item.DateCreated())); }
                catch (const winrt::hresult_error&) {}
                scan.entries.push_back(std::move(entry));
            }
            if (scan.limited) return;
        }
        if (items.Size() < PageSize) break;
    }
}
void ScanNetworkFolder(const std::string& token, const std::wstring& source, const std::string& relative,
                       unsigned depth, unsigned& visited, LibraryScan& scan, std::stop_token stop) {
    for (const auto& item : ListNetworkFolder(token, relative)) {
        if (stop.stop_requested() || scan.limited) return;
        if (++visited > MaxEntries) { scan.limited = true; return; }
        const auto child = relative.empty() ? item.name : relative + "/" + item.name;
        if (!ValidStorageRelative(child)) continue;
        if (item.folder) {
            if (depth >= 4) continue;
            // One folder that cannot be read does not hide the others.
            try { ScanNetworkFolder(token, source, child, depth + 1, visited, scan, stop); }
            catch (const NetworkStorageError& e) { AddError(scan, e.what()); }
            continue;
        }
        const auto p = std::filesystem::path{winrt::to_hstring(child).c_str()};
        auto ext = p.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!IsGameExtension(ext)) continue;
        LibraryEntry entry{p, p.stem().wstring()};
        entry.launch_path = MakeStoragePath(token, child);
        entry.source_name = source;
        entry.added = item.time;
        scan.entries.push_back(std::move(entry));
    }
}
} // namespace

bool ConsumeStorageReadFailure() { return storage_read_failure.exchange(false); }
void ReportStorageReadFailure() { storage_read_failure.store(true); }
void ForgetOpenedFolders() {
    std::scoped_lock lock{source_mutex};
    source_folders.clear();
}

namespace {
std::atomic<bool> storage_arrived{};
// How many removable drives the library should find: a volume arrives before it can be listed.
std::atomic<bool> drive_mounting{};
std::atomic<int> known_drives{};
std::mutex watcher_mutex;
winrt::Windows::Devices::Enumeration::DeviceWatcher storage_watcher{nullptr};
} // namespace
void WatchRemovableStorage() {
    using namespace winrt::Windows::Devices::Enumeration;
    std::scoped_lock lock{watcher_mutex};
    if (storage_watcher) return;
    try {
        // Disk volumes (GUID_DEVINTERFACE_VOLUME). Windows.Devices.Portable's StorageDevice selector
        // is not registered on Xbox (0x80040154).
        storage_watcher = DeviceInformation::CreateWatcher(
            L"System.Devices.InterfaceClassGuid:=\"{53F5630D-B6BF-11D0-94F2-00A0C91EFB8B}\" AND "
            L"System.Devices.InterfaceEnabled:=System.StructuredQueryType.Boolean#True");
        // The watcher first reports the drives already there; only later ones are arrivals.
        auto enumerated = std::make_shared<std::atomic<bool>>(false);
        storage_watcher.Added([enumerated](const auto&, const DeviceInformation& device) {
            if (!enumerated->load()) return;
            WriteDiag("storage: removable drive arrived: " + winrt::to_string(device.Name()));
            {
                std::scoped_lock lock{source_mutex};
                source_folders.clear();
                source_grace_end.reset(); // A drive that is still mounting gets the full wait again.
            }
            drive_mounting = true;
            storage_arrived = true;
        });
        storage_watcher.Removed([](const auto&, const DeviceInformationUpdate&) {
            ForgetOpenedFolders();
            if (known_drives > 0) --known_drives;
        });
        storage_watcher.EnumerationCompleted([enumerated](const auto&, const auto&) { *enumerated = true; });
        storage_watcher.Start();
    } catch (const winrt::hresult_error& e) {
        storage_watcher = nullptr;
        WriteDiag("storage: removable drive watcher unavailable: " + HresultText(e));
    }
}
bool ConsumeRemovableStorageArrival() { return storage_arrived.exchange(false); }
std::uint64_t StorageFileStamp(std::string_view path) {
    const auto parsed = ParseStoragePath(path);
    if (!parsed) {
        std::error_code ec;
        const auto value = std::filesystem::last_write_time(std::filesystem::u8path(path), ec);
        return ec ? 0 : static_cast<std::uint64_t>(value.time_since_epoch().count());
    }
    try {
        if (IsNetworkToken(parsed->token)) {
            const auto item = FindNetworkItem(parsed->token, parsed->relative);
            return item ? item->stamp : 0;
        }
        EnsureStorageApartment();
        const auto slash = parsed->relative.rfind('/');
        const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
        const auto name = slash == std::string::npos ? parsed->relative : parsed->relative.substr(slash + 1);
        const auto file = ResolveFolder(*parsed, parent).GetFileAsync(winrt::to_hstring(name)).get();
        return static_cast<std::uint64_t>(file.GetBasicPropertiesAsync().get().DateModified().time_since_epoch().count());
    } catch (...) { return 0; }
}
std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop) {
    return BrowseStorageFolder(path, stop, [](std::string_view name) {
        auto ext = std::filesystem::u8path(name).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
        return ext == ".nsp" || ext == ".xci" || ext == ".nca" || ext == ".nsz" || ext == ".xcz";
    });
}

std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop,
                                                     const std::function<bool(std::string_view)>& keep) {
    std::vector<StorageBrowserEntry> result;
    const auto parsed = ParseStoragePath(path);
    if (!parsed) return result;
    const auto sort = [&result] {
        std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
            return a.folder != b.folder ? a.folder > b.folder : a.name < b.name;
        });
    };
    if (IsNetworkToken(parsed->token)) {
        for (const auto& item : ListNetworkFolder(parsed->token, parsed->relative)) {
            const auto child = parsed->relative.empty() ? item.name : parsed->relative + "/" + item.name;
            if (!ValidStorageRelative(child) || (!item.folder && !keep(item.name))) continue;
            result.push_back({MakeStoragePath(parsed->token, child), std::wstring{winrt::to_hstring(item.name)},
                              item.folder, item.size});
        }
        sort();
        return result;
    }
    EnsureStorageApartment();
    const auto folder = ResolveFolder(*parsed, parsed->relative);
    for (unsigned start = 0; start < 10000 && !stop.stop_requested(); start += PageSize) {
        const auto items = folder.GetItemsAsync(start, PageSize).get();
        for (const auto& item : items) {
            const auto name = winrt::to_string(item.Name());
            const auto child = parsed->relative.empty() ? name : parsed->relative + "/" + name;
            if (!ValidStorageRelative(child)) continue;
            const bool directory = item.IsOfType(StorageItemTypes::Folder);
            if (!directory && !keep(name)) continue;
            result.push_back({MakeStoragePath(parsed->token, child), std::wstring{item.Name()}, directory});
        }
        if (items.Size() < PageSize) break;
    }
    sort();
    return result;
}

std::string RememberFolder(const StorageFolder& folder, std::string_view prefix) {
    EnsureStorageApartment();
    auto list = StorageApplicationPermissions::FutureAccessList();
    unsigned count = 0;
    std::string token;
    const auto path = folder.Path();
    for (const auto& entry : list.Entries()) {
        const auto existing = winrt::to_string(entry.Token);
        if (!existing.starts_with(prefix)) continue;
        ++count;
        // Reauthorizing the same path updates its token rather than duplicating games.
        try {
            if (!path.empty() && list.GetFolderAsync(entry.Token).get().Path() == path) token = existing;
        } catch (const winrt::hresult_error&) {
            if (!path.empty() && entry.Metadata == path) token = existing;
        }
    }
    if (token.empty()) {
        if (count >= MaxSources) throw std::runtime_error(I18n::ToUtf8(I18n::Tr(I18n::Text::FolderLimit)));
        GUID guid{};
        winrt::check_hresult(CoCreateGuid(&guid));
        token = prefix;
        const auto* bytes = reinterpret_cast<const unsigned char*>(&guid);
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(guid); ++i) { token += hex[bytes[i] >> 4]; token += hex[bytes[i] & 15]; }
    }
    list.AddOrReplace(winrt::to_hstring(token), folder, path);
    return token;
}

std::string RememberGameFolder(const StorageFolder& folder) { return RememberFolder(folder, GameTokenPrefix); }
std::string RememberContentFolder(const StorageFolder& folder) { return RememberFolder(folder, ContentTokenPrefix); }
std::vector<StorageBrowserEntry> ContentFolderSources() {
    EnsureStorageApartment(); std::vector<StorageBrowserEntry> result;
    for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries()) {
        const auto token = winrt::to_string(entry.Token);
        if (!IsSourceToken(token) || IsDriveToken(token)) continue;
        const auto name = std::filesystem::path{std::wstring{entry.Metadata}}.filename().wstring();
        result.push_back({MakeStoragePath(token), name.empty() ? L"USB" : name, true});
    }
    for (const auto& source : NetworkSources())
        result.push_back({MakeStoragePath(source.token), std::wstring{winrt::to_hstring(source.name)}, true});
    return result;
}
namespace {
/// Lower case, backslashes, no trailing one: two spellings of a folder compare equal.
std::wstring FolderKey(std::wstring text) {
    for (auto& c : text) c = c == L'/' ? L'\\' : static_cast<wchar_t>(towlower(c));
    while (!text.empty() && text.back() == L'\\') text.pop_back();
    return text;
}
std::vector<StorageFolder> RemovableDrives(std::stop_token stop) {
    std::vector<StorageFolder> drives;
    const auto deadline = std::chrono::steady_clock::now() + SourceWait;
    const bool mounting = drive_mounting.exchange(false);
    while (true) {
        drives.clear();
        for (const auto& drive : KnownFolders::RemovableDevices().GetFoldersAsync().get())
            if (drive.Path().size() >= 2 && drive.Path()[1] == L':') drives.push_back(drive);
        if (!mounting || static_cast<int>(drives.size()) > known_drives || stop.stop_requested() ||
            std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(SourceRetry);
    }
    known_drives = static_cast<int>(drives.size());
    return drives;
}
/// Lists one drive, the folders nearest its root first. A drive can hold far more than games, so
/// the walk is bounded in depth, entries and time; a folder deeper than that can still be added.
void ScanDrive(const std::wstring& root, const std::string& token, const std::wstring& source,
               const std::vector<std::wstring>& added, std::chrono::steady_clock::time_point deadline,
               LibraryScan& scan, std::stop_token stop) {
    struct Folder { std::wstring path; std::string relative; unsigned depth; };
    std::deque<Folder> pending{{FolderKey(root), {}, 0}};
    const auto began = std::chrono::steady_clock::now();
    const auto first = scan.entries.size();
    unsigned visited = 0, folders = 0, refused = 0;
    bool complete = true;
    while (!pending.empty() && complete && !stop.stop_requested()) {
        const auto folder = std::move(pending.front());
        pending.pop_front();
        // Its games are already listed under the folder the player added, or it holds updates and DLC.
        if (std::find(added.begin(), added.end(), FolderKey(folder.path)) != added.end()) continue;
        ++folders;
        WIN32_FIND_DATAW item{};
        const auto find = FindFirstFileExFromAppW((folder.path + L"\\*").c_str(), FindExInfoBasic, &item,
                                                  FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_FILE_NOT_FOUND) ++refused;
            continue;
        }
        do {
            if (++visited > MaxEntries || std::chrono::steady_clock::now() >= deadline) { complete = false; break; }
            const std::wstring_view file{item.cFileName};
            // "." and "..", hidden folders of other systems, $RECYCLE.BIN and links.
            if (file.empty() || file.front() == L'.' || file.front() == L'$' ||
                (item.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM))) continue;
            const auto name = winrt::to_string(file);
            const auto child = folder.relative.empty() ? name : folder.relative + "/" + name;
            if (!ValidStorageRelative(child)) continue;
            if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (folder.depth < 4)
                    pending.push_back({folder.path + L"\\" + item.cFileName, child, folder.depth + 1});
                continue;
            }
            const std::filesystem::path relative{winrt::to_hstring(child).c_str()};
            auto ext = winrt::to_string(relative.extension().wstring());
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            // Loose NCAs on a drive are mostly firmware and update parts, not games.
            if (!IsGameExtension(ext) || ext == ".nca") continue;
            LibraryEntry entry{relative, relative.stem().wstring()};
            entry.launch_path = MakeStoragePath(token, child);
            entry.source_name = source;
            const auto ticks = (static_cast<std::uint64_t>(item.ftCreationTime.dwHighDateTime) << 32) |
                               item.ftCreationTime.dwLowDateTime;
            // 100 ns ticks since 1601 to Unix seconds.
            if (ticks > 116444736000000000ULL)
                entry.added = static_cast<std::int64_t>((ticks - 116444736000000000ULL) / 10000000ULL);
            // Another file under the same name (another drive too) is read again.
            entry.stamp = LibraryCache::Stamp(
                (static_cast<std::uint64_t>(item.nFileSizeHigh) << 32) | item.nFileSizeLow,
                (static_cast<std::uint64_t>(item.ftLastWriteTime.dwHighDateTime) << 32) | item.ftLastWriteTime.dwLowDateTime);
            scan.entries.push_back(std::move(entry));
        } while (FindNextFileW(find, &item) && !stop.stop_requested());
        FindClose(find);
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
    WriteDiag("storage: searched drive " + winrt::to_string(root) + " in " + std::to_string(took.count()) + " ms: " +
              std::to_string(scan.entries.size() - first) + " games, " + std::to_string(folders) + " folders, " +
              std::to_string(visited) + " entries, " + std::to_string(refused) + " refused" +
              (complete ? "" : " (stopped early)"));
}
/// `added`: the folders the search leaves out, as FolderKey.
void ScanDrives(bool search, const std::vector<std::wstring>& added, LibraryScan& scan, std::stop_token stop) {
    const auto drives = search ? RemovableDrives(stop) : std::vector<StorageFolder>{};
    auto list = StorageApplicationPermissions::FutureAccessList();
    const auto token_of = [](const StorageFolder& drive) {
        return std::string{DriveTokenPrefix} + static_cast<char>(towlower(drive.Path()[0]));
    };
    // Drives that left, or all of them once the player turns the search off.
    std::vector<winrt::hstring> gone;
    for (const auto& entry : list.Entries()) {
        const auto token = winrt::to_string(entry.Token);
        if (IsDriveToken(token) && std::none_of(drives.begin(), drives.end(), [&](const auto& d) { return token_of(d) == token; }))
            gone.push_back(entry.Token);
    }
    for (const auto& token : gone) list.Remove(token);
    const auto deadline = std::chrono::steady_clock::now() + DriveSearchTime;
    for (const auto& drive : drives) {
        if (stop.stop_requested()) return;
        const std::wstring root{drive.Path()};
        try {
            const auto token = token_of(drive);
            // In the access list like an added folder, so games open the same way.
            list.AddOrReplace(winrt::to_hstring(token), drive, root);
            ScanDrive(root, token, std::wstring{drive.DisplayName()}, added, deadline, scan, stop);
        } catch (const winrt::hresult_error& e) {
            WriteDiag("storage: drive " + winrt::to_string(root) + " not searched: " + HresultText(e));
        }
    }
}
} // namespace

LibraryScan ScanExternalGameFolders(std::stop_token stop, bool find_on_drives) {
    EnsureStorageApartment();
    ForgetOpenedFolders();
    LibraryScan result;
    unsigned visited = 0, sources = 0;
    // A copy: reopening a source by path rewrites its entry in the list.
    std::vector<winrt::hstring> tokens;
    std::vector<std::wstring> scanned;
    for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries())
        tokens.push_back(entry.Token);
    for (const auto& entry_token : tokens) {
        if (stop.stop_requested()) break;
        const auto token = winrt::to_string(entry_token);
        if (!IsGameToken(token)) continue;
        if (++sources > MaxSources) { result.limited = true; break; }
        const auto first = result.entries.size();
        try {
            auto folder = OpenSource(entry_token);
            ScanFolder(folder, token, std::wstring{folder.Name()}, "", 0, visited, result, stop);
            scanned.push_back(FolderKey(std::wstring{folder.Path()}));
        } catch (const winrt::hresult_error& e) { AddError(result, ErrorText(e)); }
        DropPackageParts(result.entries, first); // Per folder: relative paths repeat across them.
        if (result.limited) break;
    }
    for (const auto& source : NetworkSources()) {
        if (stop.stop_requested() || result.limited) break;
        const auto first = result.entries.size();
        try {
            ScanNetworkFolder(source.token, std::wstring{winrt::to_hstring(source.name)}, "", 0, visited, result, stop);
        } catch (const std::exception& e) { AddError(result, e.what()); }
        DropPackageParts(result.entries, first);
    }
    // The folders added for updates, DLC and mods hold no games. One that is a whole drive is still
    // searched: its games would be lost, and its updates and DLC are told apart by their metadata.
    for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries()) {
        if (!winrt::to_string(entry.Token).starts_with(ContentTokenPrefix)) continue;
        if (auto folder = FolderKey(std::wstring{entry.Metadata}); folder.size() > 2) scanned.push_back(std::move(folder));
    }
    // A drive that cannot be searched is not an error: the player did not ask for it.
    try { ScanDrives(find_on_drives, scanned, result, stop); }
    catch (const winrt::hresult_error& e) { WriteDiag("storage: drives not searched: " + HresultText(e)); }
    return result;
}

std::optional<std::string> StoragePathForHostPath(std::wstring_view host_path) {
    EnsureStorageApartment();
    const auto lower = [](std::wstring text) {
        for (auto& c : text) c = c == L'/' ? L'\\' : static_cast<wchar_t>(towlower(c));
        return text;
    };
    const std::wstring wanted = lower(std::wstring{host_path});
    auto list = StorageApplicationPermissions::FutureAccessList();
    // The added folders first: a drive's search leaves their games to them.
    std::vector<AccessCache::AccessListEntry> sources;
    for (const auto& entry : list.Entries())
        if (IsGameToken(winrt::to_string(entry.Token))) sources.push_back(entry);
    for (const auto& entry : list.Entries())
        if (IsDriveToken(winrt::to_string(entry.Token))) sources.push_back(entry);
    for (const auto& entry : sources) {
        const auto token = winrt::to_string(entry.Token);
        // Metadata is the folder's path as it was added; a reconnected drive keeps its letter.
        std::wstring folder{entry.Metadata};
        if (folder.empty()) {
            try { folder = std::wstring{list.GetFolderAsync(entry.Token).get().Path()}; }
            catch (const winrt::hresult_error&) { continue; }
        }
        folder = lower(std::move(folder));
        while (!folder.empty() && folder.back() == L'\\') folder.pop_back();
        if (folder.empty() || wanted.size() <= folder.size() + 1 || !wanted.starts_with(folder) ||
            wanted[folder.size()] != L'\\')
            continue;
        // The relative part keeps its original case: the folder lookups are by name.
        std::wstring relative{host_path.substr(folder.size() + 1)};
        std::replace(relative.begin(), relative.end(), L'\\', L'/');
        const std::string utf8 = winrt::to_string(relative);
        if (!ValidStorageRelative(utf8)) return std::nullopt;
        return MakeStoragePath(token, utf8);
    }
    return std::nullopt;
}

FileSys::VirtualFilesystem MakeUwpFilesystem() { return std::make_shared<UwpFilesystem>(); }

std::string CheckExternalGame(std::string_view path) {
    if (!IsStoragePath(path)) return {};
    try {
        auto fs = MakeUwpFilesystem();
        last_open_error = S_OK;
        auto file = fs->OpenFile(path, FileSys::OpenMode::Read);
        if (!file && last_open_error == E_ACCESSDENIED) {
            WriteDiag("storage: access denied opening " + std::string{path});
            return I18n::ToUtf8(I18n::Tr(I18n::Text::GameAccessDenied));
        }
        if (!file) return I18n::ToUtf8(I18n::Tr(I18n::Text::GameOpenFailed));
        std::array<u8, 64> bytes{};
        const auto size = file->GetSize();
        if (!size || file->Read(bytes.data(), std::min(bytes.size(), size), 0) != std::min(bytes.size(), size))
            return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadFailed));
        // Exercise 64-bit offsets before spending time constructing the guest.
        if (size > (u64{1} << 32) + bytes.size() &&
            file->Read(bytes.data(), bytes.size(), (u64{1} << 32) + 1) != bytes.size())
            return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadPast4GiB));
        const auto count = std::min(bytes.size(), size);
        if (file->Read(bytes.data(), count, size - count) != count ||
            file->Read(bytes.data(), 1, size) != 0) return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadEndFailed));
        LOG_INFO(Frontend, "ROM storage: preflight passed size={} path={}", size, path);
        return {};
    } catch (const winrt::hresult_error& e) { return ErrorText(e); }
      catch (const std::exception& e) {
        LOG_WARNING(Frontend, "ROM storage: preflight failed path={}: {}", path, e.what());
        return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadFailed));
    }
}

bool RunRomStorageGate(bool restore, const std::function<void(std::string)>& diagnostic) {
    try {
        auto require = [](bool success, const char* message) {
            if (!success) throw std::runtime_error(message);
        };
        const auto settings = ApplicationData::Current().LocalSettings().Values();
        constexpr auto setting = L"rom-storage-gate-token";
        auto folder = ApplicationData::Current().LocalFolder().GetFolderAsync(L"rom-storage-gate").get();
        std::string token;
        if (restore) {
            require(settings.HasKey(setting), "missing gate token from preceding launch");
            token = winrt::to_string(winrt::unbox_value<winrt::hstring>(settings.Lookup(setting)));
            folder = StorageApplicationPermissions::FutureAccessList().GetFolderAsync(winrt::to_hstring(token)).get();
        } else {
            token = RememberGameFolder(folder);
            settings.Insert(setting, winrt::box_value(winrt::to_hstring(token)));
        }
        require(RememberGameFolder(folder) == token, "reauthorization duplicated the source");
        const auto path = MakeStoragePath(token, "fixture.bin");
        const auto item = folder.GetFileAsync(L"fixture.bin").get();
        const auto parent = MakeDirectory(folder, MakeStoragePath(token));
        auto direct = std::make_shared<StorageGameFile>(item, parent, path);
        auto brokered = std::make_shared<StorageGameFile>(item, parent, path, true);
        require(direct->IsDirect(), "fixture direct FromApp open failed");
        const size_t expected_size = (u64{1} << 32) + 2 * ReadChunk + 257;
        require(direct->GetSize() == expected_size && brokered->GetSize() == expected_size, "64-bit file size mismatch");
        auto verify = [&](const FileSys::VirtualFile& file, size_t offset, size_t length) {
            std::vector<u8> bytes(length, 0);
            const auto expected = offset >= expected_size ? 0 : std::min(length, expected_size - offset);
            require(file->Read(bytes.data(), length, offset) == expected, "read length/EOF mismatch");
            for (size_t i = 0; i < expected; ++i) {
                const u64 position = offset + i;
                const auto value = static_cast<u8>((position * 17) ^ (position >> 16) ^ 0x5a);
                require(bytes[i] == value, "reference bytes mismatch");
            }
        };
        for (const FileSys::VirtualFile& file : {FileSys::VirtualFile{direct}, FileSys::VirtualFile{brokered}}) {
            verify(file, 0, 2 * ReadChunk + 257);
            verify(file, 13, ReadChunk + 101); // crosses the bounded read chunk
            verify(file, (u64{1} << 32) - 97, 512);
            verify(file, (u64{1} << 32) + 1, 64);
            verify(file, expected_size - 64, 128);
            verify(file, expected_size, 64);
            verify(file, SIZE_MAX, 64);
            require(!file->Resize(0) && !file->Rename("changed.bin") &&
                    file->Write(nullptr, 1, 0) == 0, "external VFS allowed mutation");
        }
        std::atomic<bool> concurrent_ok{true};
        {
            std::array<std::jthread, 4> workers;
            for (unsigned worker = 0; worker < workers.size(); ++worker) {
                workers[worker] = std::jthread([&, worker] {
                    // Intentionally no apartment: exercise the ordinary core worker path.
                    try {
                        for (unsigned i = 0; i < 32; ++i) {
                            const size_t offset = i % 2 ? (u64{1} << 32) + 1 : 13 + worker * 29;
                            verify(direct, offset, 64);
                            verify(brokered, offset, 64);
                        }
                    } catch (...) { concurrent_ok = false; }
                });
            }
        }
        require(concurrent_ok, "concurrent offset reads mismatch");
        auto fs = MakeUwpFilesystem();
        require(fs->GetEntryType(path) == FileSys::VfsEntryType::File, "token VFS entry type mismatch");
        auto virtual_file = fs->OpenFile(path, FileSys::OpenMode::Read);
        require(bool(virtual_file), "token VFS open failed");
        verify(virtual_file, (u64{1} << 32) + 1, 64);
        require(bool(virtual_file->GetContainingDirectory()->GetFile("fixture.bin")), "sibling open failed");
        require(!fs->OpenFile(path, FileSys::OpenMode::ReadWrite), "writable external open allowed");
        require(!fs->OpenFile(MakeStoragePath(token, "../fixture.bin"), FileSys::OpenMode::Read), "traversal allowed");
        require(!fs->OpenFile(MakeStoragePath("jadyx-games-missing", "fixture.bin"), FileSys::OpenMode::Read), "missing token opened");
        require(CheckExternalGame(path).empty(), "preflight failed");
        const auto scan = ScanExternalGameFolders({});
        unsigned catalog_entries = 0;
        bool nested_a = false, nested_b = false;
        for (const auto& entry : scan.entries) {
            const auto parsed = ParseStoragePath(entry.launch_path);
            if (!parsed || parsed->token != token) continue;
            ++catalog_entries;
            nested_a |= parsed->relative == "a/same.nro";
            nested_b |= parsed->relative == "b/same.nro";
        }
        require(catalog_entries == 72 && nested_a && nested_b, "paged/nested catalog identity mismatch");
        const auto nested = fs->OpenDirectory(MakeStoragePath(token, "a"), FileSys::OpenMode::Read);
        require(bool(nested), "nested directory open failed");
        require(nested->GetParentDirectory()->GetFullPath() == MakeStoragePath(token), "directory parent escaped the source");
        auto homebrew = nested->GetFile("same.nro");
        require(homebrew && Loader::AppLoader_NRO::IdentifyType(homebrew) == Loader::FileType::NRO,
                "core loader cannot identify token-scoped homebrew");
        auto homebrew_item = folder.GetFolderAsync(L"a").get().GetFileAsync(L"same.nro").get();
        auto streamed_homebrew = std::make_shared<StorageGameFile>(homebrew_item, nested,
            MakeStoragePath(token, "a/same.nro"), true);
        require(Loader::AppLoader_NRO::IdentifyType(streamed_homebrew) == Loader::FileType::NRO,
                "core loader cannot identify brokered homebrew");
        Loader::AppLoader_NRO direct_loader{homebrew}, stream_loader{streamed_homebrew};
        std::string direct_title, stream_title;
        require(direct_loader.ReadTitle(direct_title) == stream_loader.ReadTitle(stream_title) &&
                direct_title == stream_title, "core metadata differs between backends");
        if (restore) {
            StorageApplicationPermissions::FutureAccessList().Remove(winrt::to_hstring(token));
            settings.Remove(setting);
            require(!fs->OpenFile(path, FileSys::OpenMode::Read), "revoked token opened a new file");
        }
        diagnostic(std::string("ROM storage gate PASS phase=") + (restore ? "restore" : "record") +
                   " size=" + std::to_string(expected_size) +
                   " direct+forced-WinRT reference/EOF/chunks/concurrency/token/sibling/readonly/catalog72/loader OK");
        return true;
    } catch (const winrt::hresult_error& e) {
        diagnostic("ROM storage gate FAIL: " + winrt::to_string(e.message()));
    } catch (const std::exception& e) { diagnostic(std::string("ROM storage gate FAIL: ") + e.what()); }
    return false;
}
} // namespace Jadyx
