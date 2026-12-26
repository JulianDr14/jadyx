// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/library/save_backup.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <fmt/format.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.AccessCache.h>
#include <winrt/Windows.Storage.h>
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/hle/service/acc/profile_manager.h"
#include "jadyx/storage/storage_path.h"

namespace Jadyx::SaveBackup {
namespace {

using winrt::Windows::Storage::ApplicationData;
using winrt::Windows::Storage::CreationCollisionOption;
using winrt::Windows::Storage::FileIO;
using winrt::Windows::Storage::NameCollisionOption;
using winrt::Windows::Storage::StorageDeleteOption;
using winrt::Windows::Storage::StorageFile;
using winrt::Windows::Storage::StorageFolder;
using winrt::Windows::Storage::AccessCache::StorageApplicationPermissions;

constexpr auto SelectedKey = L"save_backup_folder";
/// Written last in a copy: a folder without it is an unfinished copy and never restored.
constexpr auto MarkerName = L".jadyx-save";
constexpr auto StagingSuffix = L".new";
/// A copy set aside because this install did not write it. Never deleted by the app.
constexpr auto KeptInfix = L".kept-";
/// The copy of a save the whole console shares lies beside the player's own.
constexpr auto DeviceSuffix = L"-device";

/// Whose save it is: the current user's, or the console's (some games keep everything there).
enum class Owner { User, Device };
constexpr std::array Owners{Owner::User, Owner::Device};

/// One drive operation at a time: the background catch-up, a game's restore or backup and the
/// portal never write the same copy at once.
std::mutex drive_mutex;
std::mutex profiles_mutex;

/// The calling thread joins the MTA once; WinRT's .get() must not run on an STA.
void EnsureMta() {
    thread_local const bool joined = [] {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error&) {
            // Already in an apartment: the MTA is fine, and the UI's STA never calls here.
        }
        return true;
    }();
    (void)joined;
}

/// The current user, as a game's boot would make it.
std::optional<Common::UUID> CurrentUser() {
    std::lock_guard lock{profiles_mutex};
    Service::Account::ProfileManager profiles;
    const auto index = static_cast<std::size_t>(std::clamp<int>(
        Settings::values.current_user.GetValue(), 0, static_cast<int>(Service::Account::MAX_USERS) - 1));
    return profiles.GetUser(index);
}

std::filesystem::path SavesRoot() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) / "user" / "save";
}

/// Where the game opens that save; empty when there is no user profile.
std::filesystem::path SavePath(std::uint64_t application, Owner owner) {
    if (owner == Owner::User) return GameSavePath(application);
    // SaveDataFactory::GetFullPath: the newer layout when it exists, else the older one, where a
    // device save has no user.
    const auto saves = SavesRoot();
    const auto future = saves / "device" / fmt::format("{:016X}", application & ~0xFFull) / "0";
    std::error_code ec;
    if (std::filesystem::is_directory(future, ec)) return future;
    return saves / "0000000000000000" / std::string(32, '0') / fmt::format("{:016X}", application);
}

std::wstring CopyName(std::uint64_t application, Owner owner) {
    wchar_t name[17]{};
    std::swprintf(name, std::size(name), L"%016llX", static_cast<unsigned long long>(application));
    return owner == Owner::Device ? std::wstring{name} + DeviceSuffix : std::wstring{name};
}

std::optional<std::uint64_t> ParseProgramId(const std::wstring& name) {
    if (name.size() != 16) return std::nullopt;
    std::uint64_t value{};
    for (const wchar_t c : name) {
        value <<= 4;
        if (c >= L'0' && c <= L'9') value |= static_cast<std::uint64_t>(c - L'0');
        else if (c >= L'A' && c <= L'F') value |= static_cast<std::uint64_t>(c - L'A' + 10);
        else if (c >= L'a' && c <= L'f') value |= static_cast<std::uint64_t>(c - L'a' + 10);
        else return std::nullopt;
    }
    return value;
}

std::optional<Fingerprint> LocalFingerprint(const std::filesystem::path& folder) {
    std::error_code ec;
    if (!std::filesystem::is_directory(folder, ec)) return std::nullopt;
    std::vector<FileStamp> files;
    for (auto it = std::filesystem::recursive_directory_iterator(folder, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        FileStamp stamp;
        stamp.relative = reinterpret_cast<const char*>(
            it->path().lexically_relative(folder).generic_u8string().c_str());
        stamp.size = it->file_size(ec);
        stamp.write_time = it->last_write_time(ec).time_since_epoch().count();
        files.push_back(std::move(stamp));
    }
    if (ec) return std::nullopt;
    return MakeFingerprint(std::move(files));
}

/// The drive's folder of copies inside the selected games folder; nullptr when the backup is off
/// or the drive is not there.
StorageFolder OpenCopies(bool create) {
    const std::string token = Selected();
    if (token.empty()) return nullptr;
    const StorageFolder games =
        StorageApplicationPermissions::FutureAccessList().GetFolderAsync(winrt::to_hstring(token)).get();
    if (create) {
        return games.CreateFolderAsync(winrt::hstring{FolderName}, CreationCollisionOption::OpenIfExists).get();
    }
    const auto item = games.TryGetItemAsync(winrt::hstring{FolderName}).get();
    return item ? item.try_as<StorageFolder>() : nullptr;
}

StorageFolder ChildFolder(const StorageFolder& parent, const std::wstring& name) {
    const auto item = parent.TryGetItemAsync(winrt::hstring{name}).get();
    return item ? item.try_as<StorageFolder>() : nullptr;
}

std::optional<Fingerprint> ReadMarker(const StorageFolder& copy) {
    const auto item = copy.TryGetItemAsync(MarkerName).get();
    const auto file = item ? item.try_as<StorageFile>() : nullptr;
    if (!file) return std::nullopt;
    Fingerprint fingerprint;
    if (!ParseFingerprint(winrt::to_string(FileIO::ReadTextAsync(file).get()), fingerprint))
        return std::nullopt;
    return fingerprint;
}

void WriteMarker(const StorageFolder& copy, const Fingerprint& fingerprint) {
    const auto file = copy.CreateFileAsync(MarkerName, CreationCollisionOption::ReplaceExisting).get();
    FileIO::WriteTextAsync(file, winrt::to_hstring(FormatFingerprint(fingerprint))).get();
}

void CopyToDrive(const std::filesystem::path& from, const StorageFolder& to) {
    for (const auto& entry : std::filesystem::directory_iterator(from)) {
        const auto name = winrt::hstring{entry.path().filename().wstring()};
        if (entry.is_directory()) {
            CopyToDrive(entry.path(), to.CreateFolderAsync(name, CreationCollisionOption::OpenIfExists).get());
        } else if (entry.is_regular_file()) {
            StorageFile::GetFileFromPathAsync(winrt::hstring{entry.path().wstring()})
                .get()
                .CopyAsync(to, name, NameCollisionOption::ReplaceExisting)
                .get();
        }
    }
}

void CopyFromDrive(const StorageFolder& from, const std::filesystem::path& to) {
    std::filesystem::create_directories(to);
    const StorageFolder target =
        StorageFolder::GetFolderFromPathAsync(winrt::hstring{to.wstring()}).get();
    for (const auto& item : from.GetItemsAsync().get()) {
        if (const auto folder = item.try_as<StorageFolder>()) {
            CopyFromDrive(folder, to / std::wstring{folder.Name()});
        } else if (const auto file = item.try_as<StorageFile>()) {
            if (file.Name() == MarkerName) continue;
            file.CopyAsync(target, file.Name(), NameCollisionOption::ReplaceExisting).get();
        }
    }
}

/// The complete copy of `application`: the copy itself, or an unfinished swap's staging folder.
StorageFolder FindCopy(const StorageFolder& copies, std::uint64_t application, Owner owner) {
    const auto name = CopyName(application, owner);
    for (const auto& candidate : {name, name + StagingSuffix}) {
        const auto folder = ChildFolder(copies, candidate);
        if (folder && ReadMarker(folder)) return folder;
    }
    return nullptr;
}

bool HasFiles(const std::filesystem::path& folder) {
    const auto fingerprint = LocalFingerprint(folder);
    return fingerprint && fingerprint->files != 0;
}

/// Which copy on the drive this install last wrote or restored for that save. A
/// copy that is not that one holds progress this save does not come from: another console or
/// profile, or a save that could not be restored before the game made a new one.
std::filesystem::path SyncedPath(std::uint64_t application, Owner owner) {
    const auto folder = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save-backup-synced";
    if (owner == Owner::Device) return folder / fmt::format("device-{:016X}", application);
    const auto user = CurrentUser();
    if (!user) return {};
    return folder / fmt::format("{}-{:016X}", user->RawString(), application);
}

std::optional<Fingerprint> ReadSynced(std::uint64_t application, Owner owner) {
    const auto path = SyncedPath(application, owner);
    if (path.empty()) return std::nullopt;
    std::ifstream file{path, std::ios::binary};
    if (!file) return std::nullopt;
    std::ostringstream text;
    text << file.rdbuf();
    Fingerprint fingerprint;
    if (!ParseFingerprint(text.str(), fingerprint)) return std::nullopt;
    return fingerprint;
}

/// A record that is lost or half written only makes the next backup set the copy aside.
void WriteSynced(std::uint64_t application, Owner owner, const Fingerprint& fingerprint) {
    const auto path = SyncedPath(application, owner);
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream{path, std::ios::binary | std::ios::trunc} << FormatFingerprint(fingerprint);
}

void ForgetSynced(std::uint64_t application, Owner owner) {
    const auto path = SyncedPath(application, owner);
    std::error_code ec;
    if (!path.empty()) std::filesystem::remove(path, ec);
}

void SetAside(const StorageFolder& copy, const std::wstring& name) {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    copy.RenameAsync(winrt::hstring{name + KeptInfix + std::to_wstring(seconds)},
                     NameCollisionOption::GenerateUniqueName).get();
    LOG_WARNING(Frontend, "Save backup: a copy this install did not write was kept as {}",
                winrt::to_string(copy.Name()));
}

void BackupLocked(std::uint64_t application, Owner owner) {
    const auto local = SavePath(application, owner);
    const auto fingerprint = local.empty() ? std::nullopt : LocalFingerprint(local);
    // Nothing to keep: a copy is never replaced by an empty save.
    if (!fingerprint || fingerprint->files == 0) return;
    const StorageFolder copies = OpenCopies(true);
    if (!copies) return;
    const auto name = CopyName(application, owner);
    const StorageFolder current = ChildFolder(copies, name);
    const auto marker = current ? ReadMarker(current) : std::nullopt;
    if (marker == fingerprint) {
        WriteSynced(application, owner, *fingerprint);
        return;
    }
    // Copied beside the old copy, which goes only once the new one is complete.
    const StorageFolder staging =
        copies.CreateFolderAsync(winrt::hstring{name + StagingSuffix}, CreationCollisionOption::ReplaceExisting).get();
    CopyToDrive(local, staging);
    WriteMarker(staging, *fingerprint);
    if (marker && marker != ReadSynced(application, owner)) SetAside(current, name);
    else if (current) current.DeleteAsync(StorageDeleteOption::PermanentDelete).get();
    staging.RenameAsync(winrt::hstring{name}).get();
    WriteSynced(application, owner, *fingerprint);
    LOG_INFO(Frontend, "Save backup {:016X}{}: copied to the drive ({} files, {} bytes)", application,
             owner == Owner::Device ? " (console)" : "", fingerprint->files, fingerprint->bytes);
}

/// The program ids with a save of the current user or the console here, in both layouts.
std::vector<std::uint64_t> LocalSaves() {
    std::vector<std::uint64_t> result;
    const auto user = CurrentUser();
    if (!user) return result;
    const auto root = SavesRoot();
    const auto id = user->AsU128();
    std::error_code ec;
    const auto collect = [&](const std::filesystem::path& folder) {
        for (auto it = std::filesystem::directory_iterator(folder, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            if (const auto program = ParseProgramId(it->path().filename().wstring())) result.push_back(*program);
        }
        ec.clear();
    };
    collect(root / "0000000000000000" / fmt::format("{:016X}{:016X}", id[1], id[0]));
    collect(root / "account" / user->RawString());
    collect(root / "0000000000000000" / std::string(32, '0'));
    collect(root / "device");
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

std::mutex catch_up_mutex;
std::jthread catch_up;
std::atomic<bool> catch_up_again{};
std::atomic<bool> catch_up_running{};

/// Whether the drive can take copies now; logged once when it cannot (unplugged, say), rather
/// than once per save.
bool DriveReady() {
    try {
        std::lock_guard lock{drive_mutex};
        return static_cast<bool>(OpenCopies(true));
    } catch (const winrt::hresult_error& e) {
        LOG_WARNING(Frontend, "Save backup: the drive is not available: {}", winrt::to_string(e.message()));
        return false;
    }
}

void RunCatchUp(std::stop_token stop) {
    EnsureMta();
    for (;;) {
        if (DriveReady()) {
            for (const std::uint64_t application : LocalSaves()) {
                if (stop.stop_requested()) break;
                Backup(application);
            }
        }
        // Under the lock StartCatchUp takes: a request that arrives now is never lost.
        std::lock_guard lock{catch_up_mutex};
        if (!catch_up_again || stop.stop_requested()) {
            catch_up_running = false;
            return;
        }
        catch_up_again = false;
    }
}

} // Anonymous namespace

std::filesystem::path GameSavePath(std::uint64_t application) {
    const auto user = CurrentUser();
    if (!user) return {};
    // SaveDataFactory::GetFullPath: the newer account layout when it exists, else the older one.
    const auto saves = SavesRoot();
    const auto future = saves / "account" / user->RawString() / fmt::format("{:016X}", application & ~0xFFull) / "0";
    std::error_code ec;
    if (std::filesystem::is_directory(future, ec)) return future;
    const auto id = user->AsU128();
    return saves / "0000000000000000" / fmt::format("{:016X}{:016X}", id[1], id[0]) /
           fmt::format("{:016X}", application);
}

std::vector<std::optional<Fingerprint>> SaveFingerprints(std::uint64_t application) {
    std::vector<std::optional<Fingerprint>> result;
    if (application == 0) return result;
    for (const Owner owner : Owners) {
        const auto folder = SavePath(application, owner);
        result.push_back(folder.empty() ? std::nullopt : LocalFingerprint(folder));
    }
    return result;
}

std::vector<Target> Targets() {
    std::vector<Target> result;
    try {
        // Synchronous: the settings page lists them on the UI thread.
        for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries()) {
            std::string token = winrt::to_string(entry.Token);
            if (!IsGameToken(token)) continue;
            // Metadata is the folder's path as it was added.
            auto name = std::filesystem::path{std::wstring{entry.Metadata}}.filename().wstring();
            if (name.empty()) name = std::filesystem::path{std::wstring{entry.Metadata}}.root_name().wstring();
            result.push_back({std::move(token), name.empty() ? std::wstring{L"USB"} : std::move(name)});
        }
    } catch (const winrt::hresult_error& e) {
        LOG_WARNING(Frontend, "Save backup: games folders not listed: {}", winrt::to_string(e.message()));
    }
    return result;
}

std::string Selected() {
    try {
        const auto values = ApplicationData::Current().LocalSettings().Values();
        if (!values.HasKey(SelectedKey)) return {};
        std::string token = winrt::to_string(winrt::unbox_value<winrt::hstring>(values.Lookup(SelectedKey)));
        return IsGameToken(token) ? token : std::string{};
    } catch (const winrt::hresult_error&) {
        return {};
    }
}

void Select(const std::string& token) {
    try {
        const auto values = ApplicationData::Current().LocalSettings().Values();
        if (token.empty()) values.Remove(SelectedKey);
        else values.Insert(SelectedKey, winrt::box_value(winrt::to_hstring(token)));
        LOG_INFO(Frontend, "Save backup: {}", token.empty() ? std::string{"off"} : "on, folder " + token);
    } catch (const winrt::hresult_error& e) {
        LOG_WARNING(Frontend, "Save backup: choice not saved: {}", winrt::to_string(e.message()));
        return;
    }
    if (!token.empty()) StartCatchUp();
}

void AdoptIfItHasSaves(const std::string& token) {
    if (!IsGameToken(token) || !Selected().empty()) return;
    try {
        EnsureMta();
        const StorageFolder games =
            StorageApplicationPermissions::FutureAccessList().GetFolderAsync(winrt::to_hstring(token)).get();
        if (!ChildFolder(games, std::wstring{FolderName})) return;
        LOG_INFO(Frontend, "Save backup: the added games folder holds saves; backing up there");
        Select(token);
    } catch (const winrt::hresult_error& e) {
        LOG_WARNING(Frontend, "Save backup: added folder not checked: {}", winrt::to_string(e.message()));
    }
}

static bool RestoreLocked(std::uint64_t application, Owner owner) {
    try {
        EnsureMta();
        const auto local = SavePath(application, owner);
        if (local.empty() || HasFiles(local)) return false;
        // No save here: unless the copy is restored below, what the game makes is a new save.
        ForgetSynced(application, owner);
        const StorageFolder copies = OpenCopies(false);
        const StorageFolder copy = copies ? FindCopy(copies, application, owner) : nullptr;
        if (!copy) return false;
        // Copied beside the target and moved in once complete: a failed copy leaves no half save.
        auto restoring = local;
        restoring += L".restore";
        std::filesystem::remove_all(restoring);
        CopyFromDrive(copy, restoring);
        std::filesystem::remove_all(local);
        std::filesystem::create_directories(local.parent_path());
        std::filesystem::rename(restoring, local);
        // Copying gave the files new write times: the copy is marked as this save, so the next
        // backup does not copy it straight back.
        if (const auto fingerprint = LocalFingerprint(local)) {
            WriteMarker(copy, *fingerprint);
            WriteSynced(application, owner, *fingerprint);
        }
        LOG_INFO(Frontend, "Save backup {:016X}: restored from the drive", application);
        return true;
    } catch (const winrt::hresult_error& e) {
        LOG_WARNING(Frontend, "Save backup {:016X}: not restored: {}", application, winrt::to_string(e.message()));
    } catch (const std::exception& e) {
        LOG_WARNING(Frontend, "Save backup {:016X}: not restored: {}", application, e.what());
    }
    return false;
}

bool Restore(std::uint64_t application) {
    if (application == 0 || Selected().empty()) return false;
    std::lock_guard lock{drive_mutex};
    bool restored = false;
    for (const Owner owner : Owners) restored |= RestoreLocked(application, owner);
    return restored;
}

void Backup(std::uint64_t application) {
    if (application == 0 || Selected().empty()) return;
    std::lock_guard lock{drive_mutex};
    // One that fails does not keep the other from being copied.
    for (const Owner owner : Owners) {
        try {
            EnsureMta();
            BackupLocked(application, owner);
        } catch (const winrt::hresult_error& e) {
            LOG_WARNING(Frontend, "Save backup {:016X}: not copied: {}", application, winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            LOG_WARNING(Frontend, "Save backup {:016X}: not copied: {}", application, e.what());
        }
    }
}

void StartCatchUp() {
    if (Selected().empty()) return;
    std::lock_guard lock{catch_up_mutex};
    if (catch_up_running.load()) {
        catch_up_again = true; // the running pass goes over the saves once more
        return;
    }
    if (catch_up.joinable()) catch_up.join(); // finished: it cleared catch_up_running last
    catch_up_running = true;
    catch_up_again = false;
    catch_up = std::jthread{RunCatchUp};
}

void StopCatchUp() {
    std::jthread worker;
    {
        // Joined outside the lock: the worker takes it once more before it ends.
        std::lock_guard lock{catch_up_mutex};
        worker = std::move(catch_up);
    }
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
}

} // namespace Jadyx::SaveBackup
