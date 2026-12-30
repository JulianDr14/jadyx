// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/mods/mod_session.h"

#include <algorithm>
#include <chrono>

#include <fmt/format.h>
#include <winrt/base.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/vfs/vfs.h"
#include "jadyx/cheats/cheat_catalog.h"
#include "jadyx/i18n/localization.h"
#include "jadyx/mods/archive_volumes.h"
#include "jadyx/mods/game_romfs.h"
#include "jadyx/mods/mod_framework.h"
#include "jadyx/mods/mod_inspect.h"
#include "jadyx/mods/mod_settings.h"
#include "jadyx/mods/mod_web.h"
#include "jadyx/network/error_report.h"
#include "jadyx/storage/atomic_file.h"
#include "jadyx/storage/storage_path.h"
#include "jadyx/storage/utf8.h"
#include "jadyx/storage/uwp_rom_storage.h"

namespace Jadyx::Mods {
namespace {
namespace fs = std::filesystem;

std::int64_t Now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// Archives on internal storage go here (LocalState\jadyx\mods\inbox), through the Device Portal.
fs::path InboxFolder() {
    return DefaultModPaths().data / "inbox";
}

std::string Utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

const char* ErrorName(ModError error) {
    switch (error) {
    case ModError::None: return "none";
    case ModError::NotAMod: return "not a mod";
    case ModError::Encrypted: return "encrypted";
    case ModError::Unreadable: return "unreadable";
    case ModError::TooLarge: return "too large";
    case ModError::Space: return "no space";
    case ModError::Write: return "write failed";
    case ModError::Cancelled: return "cancelled";
    case ModError::Unavailable: return "source gone";
    case ModError::Network: return "network";
    case ModError::Checksum: return "checksum";
    case ModError::NeedsSkyline: return "needs a plugin loader";
    case ModError::NeedsArcropolis: return "ARCropolis mod for another game";
    case ModError::Documents: return "only documents";
    case ModError::PcVersion: return "for the PC version";
    case ModError::NoSave: return "no save to replace";
    }
    return "unknown";
}

const char* SourceName(SourceKind kind) {
    switch (kind) {
    case SourceKind::Local: return "local";
    case SourceKind::Archive: return "archive";
    case SourceKind::GameBanana: return "GameBanana";
    case SourceKind::Cnx: return "CNX";
    case SourceKind::GitHub: return "GitHub";
    }
    return "unknown";
}

/// A download that is one plugin file, not an archive (smashline's release is a bare .nro).
bool IsLonePlugin(std::string_view name) {
    if (name.size() < 5 || name.find_first_of("/\\") != std::string_view::npos) return false;
    auto end = std::string{name.substr(name.size() - 4)};
    for (auto& c : end) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return end == ".nro";
}

fs::path Utf8Path(const std::string& text) {
    return fs::path{std::u8string{text.begin(), text.end()}};
}

/// An archive volume read through the app's file system: internal paths and USB drives alike.
class VfsSource final : public ArchiveSource {
public:
    explicit VfsSource(FileSys::VirtualFile file_) : file{std::move(file_)}, size{file->GetSize()} {}

    std::uint64_t Size() const override {
        return size;
    }

    std::size_t Read(std::uint64_t offset, std::uint8_t* out, std::size_t length) override {
        // libarchive calls this from C: an exception (a USB drive pulled out) must not cross it.
        // A short read ends the archive early, which reads as damaged.
        try {
            return file->Read(out, length, static_cast<std::size_t>(offset));
        } catch (...) {
            return 0;
        }
    }

private:
    FileSys::VirtualFile file;
    std::uint64_t size;
};

/// Opens every volume, or none: an archive with a volume missing cannot be read. Folders the
/// player gave (USB drives) are read through the app's file system; internal storage directly.
std::vector<std::unique_ptr<ArchiveSource>> OpenVolumes(const std::vector<std::string>& paths) {
    const auto filesystem = MakeUwpFilesystem();
    std::vector<std::unique_ptr<ArchiveSource>> volumes;
    for (const auto& path : paths) {
        if (!IsStoragePath(path)) {
            auto source = OpenFileSource(Utf8Path(path));
            if (!source) return {};
            volumes.push_back(std::move(source));
            continue;
        }
        auto file = filesystem->OpenFile(path, FileSys::OpenMode::Read);
        if (file == nullptr) return {};
        volumes.push_back(std::make_unique<VfsSource>(std::move(file)));
    }
    return volumes;
}

/// Names the mods of an online mod's archive after it: the archive's own folder names are often
/// a title id or a file name. Variants keep theirs after the mod's.
void NameAfter(std::vector<ModCandidate>& candidates, const std::string& name) {
    if (name.empty()) return;
    for (auto& candidate : candidates)
        candidate.name = candidates.size() == 1 ? name : name + " \xC2\xB7 " + candidate.name;
}

/// A download that can not be installed again is deleted; one that stopped for a reason the
/// player can fix (space, a cancel) stays, and asking for it again installs it without a download.
bool KeepDownload(ModError error) {
    return error == ModError::Space || error == ModError::Cancelled || error == ModError::Write ||
           error == ModError::NoSave;
}

/// Why an archive with no mods in it installs nothing.
ModError NothingIn(const LayoutPlan& plan) {
    switch (plan.need) {
    case ModNeed::Skyline: return ModError::NeedsSkyline;
    case ModNeed::Arcropolis: return ModError::NeedsArcropolis;
    case ModNeed::Documents: return ModError::Documents;
    case ModNeed::PcVersion: return ModError::PcVersion;
    case ModNeed::None: break;
    }
    return ModError::NotAMod;
}

/// Where the archives inside an archive are extracted while the player picks and installs. Not in
/// the mods folder: its scratch is cleared before each install.
fs::path InnerFolder() {
    return Web::CacheFolder() / "inner";
}

void ClearInner(ModsSnapshot& state) {
    if (state.inner.empty()) return;
    std::error_code ec;
    fs::remove_all(InnerFolder(), ec);
    state.inner.clear();
}

std::vector<FrameworkMod> FrameworkView(const std::vector<InstalledMod>& mods) {
    std::vector<FrameworkMod> view;
    for (const auto& mod : mods) view.push_back({&mod.record, &mod.contents});
    return view;
}

bool IsArchiveName(std::string_view name) {
    return Detail::ParseVolume(name).has_value();
}

/// A folder's subfolders, then its archives (split ones as one row).
std::vector<FileRow> FolderRows(const std::vector<StorageBrowserEntry>& entries) {
    std::vector<FileRow> rows;
    std::vector<FolderFile> files;
    for (const auto& entry : entries) {
        if (entry.folder) rows.push_back({FileRow::Kind::Folder, entry.name, entry.path, {}});
        else files.push_back({Utf16ToUtf8(entry.name), entry.path});
    }
    for (auto& archive : GroupArchives(files)) {
        std::wstring name = Utf8ToUtf16(archive.name);
        if (archive.volumes.size() > 1)
            name += L"  ·  " + I18n::Format(I18n::Text::ModsVolumes, {std::to_wstring(archive.volumes.size())});
        rows.push_back({FileRow::Kind::Archive, std::move(name), archive.volumes.front(), std::move(archive.volumes)});
    }
    return rows;
}

/// The top of the Files tab: add a folder, internal storage, then every folder the player gave.
void ShowSources(ModsSnapshot& state) {
    state.folder.clear();
    state.folder_name.clear();
    state.files.clear();
    state.files.push_back({FileRow::Kind::AddFolder, std::wstring{I18n::Tr(I18n::Text::ModsAddFolder)}, {}, {}});
    state.files.push_back({FileRow::Kind::Folder, std::wstring{I18n::Tr(I18n::Text::ModsInternal)},
                           Utf8(InboxFolder()), {}});
    for (const auto& source : ContentFolderSources())
        state.files.push_back({FileRow::Kind::Folder, source.name, source.path, {}});
}

/// Internal storage, listed with std::filesystem (the USB drives go through BrowseStorageFolder).
std::vector<StorageBrowserEntry> BrowseInternal(const fs::path& folder) {
    std::vector<StorageBrowserEntry> entries;
    std::error_code ec;
    for (fs::directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
        const bool directory = it->is_directory(ec);
        const auto name = it->path().filename().wstring();
        if (!directory && !IsArchiveName(Utf16ToUtf8(name))) continue;
        entries.push_back({Utf8(it->path()), name, directory});
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.folder != b.folder ? a.folder > b.folder : a.name < b.name;
    });
    return entries;
}

} // namespace

ModSession::ModSession(std::uint64_t title_id_, std::string build_id_, std::string game_path_,
                       std::string game_name_, bool show_sensitive)
    : title_id{title_id_}, build_id{std::move(build_id_)}, game_path{std::move(game_path_)}, game_name{game_name_},
      library{DefaultModPaths(), title_id_,
              {std::string{Cheats::OnlineGameplayMod}, std::string{Cheats::OnlineGraphicsMod}}},
      store{title_id_, std::move(game_name_), show_sensitive, DefaultModPaths().data},
      downloads{Web::CacheFolder() / "downloads"} {
    Start(ModJob::Loading, [this](ModsSnapshot& state, std::stop_token) {
        ModDownloads::Trim(Web::CacheFolder() / "downloads");
        std::error_code ec;
        fs::remove_all(InnerFolder(), ec); // Left by an app closed while the player picked.
        Reload(state);
        fs::create_directories(InboxFolder(), ec);
        ShowSources(state);
    });
}

ModSession::~ModSession() {
    worker.request_stop();
    if (worker.joinable()) worker.join();
}

void ModSession::Start(ModJob kind, Job job) {
    if (Busy()) return;
    done = 0;
    total = 0;
    running = kind;
    std::packaged_task<ModsSnapshot(std::stop_token)> task{
        [job = std::move(job), state = view](std::stop_token stop) mutable {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            struct Apartment {
                ~Apartment() { winrt::uninit_apartment(); }
            } apartment;
            state.error = ModError::None;
            try {
                job(state, stop);
            } catch (const winrt::hresult_error& error) {
                LOG_WARNING(Frontend, "Mods: storage error {:08X}", static_cast<std::uint32_t>(error.code()));
                state.error = ModError::Unavailable;
            } catch (const std::exception& error) {
                LOG_WARNING(Frontend, "Mods: {}", error.what());
                state.error = ModError::Write;
            }
            if (stop.stop_requested() && state.error == ModError::None) state.error = ModError::Cancelled;
            return state;
        }};
    pending = task.get_future();
    worker = std::jthread{std::move(task)};
}

ModJob ModSession::Poll() {
    if (!Busy() || pending.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return ModJob::None;
    const ModJob finished = std::exchange(running, ModJob::None);
    try {
        view = pending.get();
    } catch (...) {
        view.error = ModError::Write;
    }
    if (worker.joinable()) worker.join();
    if (finished == ModJob::Installing || finished == ModJob::Removing) changed = true;
    if (finished == ModJob::Loading && !checked_updates) {
        checked_updates = true;
        std::vector<ModRecord> records;
        for (const auto& mod : view.mods) records.push_back(mod.record);
        store.CheckUpdates(records);
    }
    // Asked for when the page opens too: a download that failed is tried again.
    if (finished == ModJob::Loading || (finished == ModJob::Installing && view.error == ModError::None))
        QueueFramework();
    return finished;
}

bool ModSession::Tick() {
    bool redraw = store.Poll();
    redraw |= store.TakePictures();
    // Progress bars and the store's spinner move while either works.
    redraw |= downloads.Active() || store.Working();
    if (!Busy() && view.candidates.empty()) {
        if (auto finished = downloads.TakeFinished()) {
            framework_queued.erase(finished->request.key);
            if (finished->error != ModError::None) notice = finished->error;
            else InstallDownload(std::move(*finished));
            redraw = true;
        }
    }
    return redraw;
}

void ModSession::QueueFramework() {
    if (title_id != ArcropolisTitle) return;
    const auto mods = FrameworkView(view.mods);
    for (const auto& part : FrameworkParts) {
        if (!NeedsFrameworkPart(mods, part) || FindFrameworkPart(mods, part) != std::string::npos ||
            framework_queued.contains(std::string{part.key}))
            continue;
        DownloadRequest request;
        request.key = part.key;
        request.name = std::string{part.name} + ' ' + std::string{part.version};
        request.title = request.name;
        request.url = part.url;
        request.sha256 = part.sha256;
        request.size = part.bytes;
        request.replace = OlderFrameworkPart(mods, part);
        request.source = {SourceKind::GitHub, std::string{part.archive}, 0, 0, std::string{part.version}, 0,
                          std::string{part.url}};
        LOG_INFO(Frontend, "Mods: downloading {} for the installed mods", request.name);
        framework_queued.insert(request.key);
        downloads.Enqueue(std::move(request));
        framework_notice = true;
    }
}

void ModSession::RaiseFramework(ModsSnapshot& state) {
    if (title_id != ArcropolisTitle || state.error != ModError::None || !NeedsFramework(FrameworkView(state.mods)))
        return;
    bool moved = false;
    for (const auto& part : FrameworkParts) {
        const auto index = FindFrameworkPart(FrameworkView(state.mods), part);
        if (index == std::string::npos || !NeedsFrameworkPart(FrameworkView(state.mods), part)) continue;
        // Nothing above it has its file: it is the one the game gets.
        const bool shadowed = std::any_of(state.mods.begin(), state.mods.begin() + index, [&](const InstalledMod& mod) {
            return mod.record.enabled &&
                   std::find(mod.contents.files.begin(), mod.contents.files.end(), part.file) != mod.contents.files.end();
        });
        if (state.mods[index].record.enabled && !shadowed) continue;
        std::vector<ModRecord> records;
        for (const auto& mod : state.mods) records.push_back(mod.record);
        if (!library.Promote(records, index)) return;
        std::rotate(state.mods.begin(), state.mods.begin() + index, state.mods.begin() + index + 1);
        state.mods.front().record.enabled = true;
        LOG_INFO(Frontend, "Mods: {} moved above the mods that bring another copy", part.name);
        moved = true;
    }
    if (moved) Analyze(state);
}

bool ModSession::HasLoader() const {
    const auto paths = DefaultModPaths();
    return HasPluginLoader(paths.load, Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir), TitleFolder(title_id),
                           DisabledFolders(paths, title_id));
}

bool ModSession::HasUpdate(std::size_t index) const {
    return index < view.mods.size() && store.State().updates.contains(view.mods[index].record.folder);
}

void ModSession::OpenUpdate(std::size_t index) {
    if (index < view.mods.size()) store.OpenUpdate(view.mods[index].record.folder, view.mods[index].record.name);
}

bool ModSession::Download(std::size_t file) {
    auto request = store.Request(file);
    if (!request) return false;
    downloads.Enqueue(std::move(*request));
    return true;
}

void ModSession::Reload(ModsSnapshot& state) {
    const auto records = library.Load(Now());
    state.mods.clear();
    for (const auto& record : records)
        state.mods.push_back({record, InspectFolder(library.FolderPath(record.folder)), {}, {}, {}});
    state.missing.clear();
    if (title_id == ArcropolisTitle)
        if (const auto log = ReadWholeFile(Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "jadyx_mods.txt"))
            state.missing = FindMissingPlugins(*log);
    Analyze(state);
    state.free_space = library.FreeSpace();
    state.mods_bytes = 0;
    for (const auto& mod : state.mods) state.mods_bytes += mod.contents.bytes;
    state.loaded = true;
}

void ModSession::Analyze(ModsSnapshot& state) const {
    std::vector<ModContents> contents;
    std::vector<bool> enabled;
    for (const auto& mod : state.mods) {
        contents.push_back(mod.contents);
        enabled.push_back(mod.record.enabled);
    }
    auto conflicts = FindConflicts(contents, enabled);
    for (std::size_t i = 0; i < state.mods.size(); ++i) {
        state.mods[i].compat = CheckCompat(state.mods[i].contents, build_id);
        state.mods[i].conflicts = std::move(conflicts[i]);
        state.mods[i].missing.clear();
    }
    const auto has = [](const ModContents& mod, const std::string& file) {
        return std::find(mod.files.begin(), mod.files.end(), file) != mod.files.end();
    };
    for (const auto& entry : state.missing) {
        const bool there = std::any_of(state.mods.begin(), state.mods.end(), [&](const InstalledMod& other) {
            return other.record.enabled && has(other.contents, "romfs/skyline/plugins/" + entry.plugin);
        });
        if (there) continue;
        const auto code = "sdmc/ultimate/mods/" + entry.mod + "/plugin.nro";
        for (auto& installed : state.mods)
            if (has(installed.contents, code)) installed.missing.push_back(entry.plugin);
    }
}

bool ModSession::Toggle(std::size_t index) {
    if (Busy() || index >= view.mods.size()) return true;
    auto& record = view.mods[index].record;
    record.enabled = !record.enabled;
    Analyze(view);
    changed = true;
    std::vector<ModRecord> records;
    for (const auto& mod : view.mods) records.push_back(mod.record);
    return library.Save(records);
}

bool ModSession::Move(std::size_t from, std::size_t to) {
    if (Busy() || from >= view.mods.size() || to >= view.mods.size() || from == to) return true;
    auto& mods = view.mods;
    if (from < to) std::rotate(mods.begin() + from, mods.begin() + from + 1, mods.begin() + to + 1);
    else std::rotate(mods.begin() + to, mods.begin() + from, mods.begin() + from + 1);
    Analyze(view);
    changed = true;
    std::vector<ModRecord> records;
    for (const auto& mod : mods) records.push_back(mod.record);
    return library.Save(records);
}

void ModSession::Remove(std::size_t index) {
    if (index >= view.mods.size()) return;
    Start(ModJob::Removing, [this, folder = view.mods[index].record.folder](ModsSnapshot& state, std::stop_token) {
        auto records = library.Load(Now());
        state.error = library.Remove(records, folder);
        if (state.error == ModError::None) LOG_INFO(Frontend, "Mods: removed {}", folder);
        Reload(state);
    });
}

void ModSession::Browse(std::string folder, std::wstring name) {
    Start(ModJob::Browsing, [folder = std::move(folder), name = std::move(name)](ModsSnapshot& state,
                                                                              std::stop_token stop) {
        const auto entries = IsStoragePath(folder)
                                  ? BrowseStorageFolder(folder, stop, IsArchiveName)
                                  : BrowseInternal(fs::path{std::u8string{folder.begin(), folder.end()}});
        state.files = FolderRows(entries);
        state.folder = folder;
        state.folder_name = name;
    });
}

void ModSession::Open(std::size_t row) {
    if (Busy() || row >= view.files.size()) return;
    const FileRow file = view.files[row];
    switch (file.kind) {
    case FileRow::Kind::AddFolder:
        folder_request = true;
        return;
    case FileRow::Kind::Folder:
        Browse(file.path, file.name);
        return;
    case FileRow::Kind::Archive:
        break;
    }
    Start(ModJob::Reading, [this, file](ModsSnapshot& state, std::stop_token stop) {
        state.archive = file.name;
        state.archive_volumes = file.volumes;
        state.candidates.clear();
        ClearInner(state);
        state.origin = {SourceKind::Archive, Utf8(Utf8Path(file.path).filename())};
        state.origin_name.clear();
        state.replace.clear();
        state.downloaded.clear();
        auto volumes = OpenVolumes(file.volumes);
        if (volumes.empty()) {
            state.error = ModError::Unavailable;
            return;
        }
        const auto listing = ListArchive(volumes, stop);
        if (listing.error != ArchiveError::None) {
            LOG_WARNING(Frontend, "Mods: cannot read {}: {}", Utf16ToUtf8(file.name), listing.detail);
            state.error = FromArchiveError(listing.error);
            ReportProblem(state, "cannot read the archive", listing.detail, {}, {});
            return;
        }
        const auto archive_name = fs::path{std::u8string{file.path.begin(), file.path.end()}}.filename();
        auto plan = PlanArchive(listing.items, Utf8(archive_name));
        if (plan.candidates.empty() && plan.need == ModNeed::None) plan = PlanInner(state, listing.items, stop);
        LOG_INFO(Frontend, "Mods: {} ({}) has {} files, {} mods", Utf16ToUtf8(file.name), listing.format,
                 listing.items.size(), plan.candidates.size());
        if (plan.candidates.empty()) {
            if (state.error == ModError::None) state.error = NothingIn(plan);
            ReportProblem(state, "nothing in the archive installs", {}, {}, listing.items);
        }
        state.candidates = std::move(plan.candidates);
    });
}

void ModSession::Up() {
    if (Busy() || view.folder.empty()) return;
    // Up one level inside the source; from a source's top, back to the sources.
    if (const auto storage = ParseStoragePath(view.folder)) {
        if (!storage->relative.empty()) {
            const auto slash = storage->relative.rfind('/');
            const auto parent = slash == std::string::npos ? std::string{} : storage->relative.substr(0, slash);
            Browse(MakeStoragePath(storage->token, parent), view.folder_name);
            return;
        }
    } else {
        const fs::path folder{std::u8string{view.folder.begin(), view.folder.end()}};
        if (folder != InboxFolder()) {
            Browse(Utf8(folder.parent_path()), view.folder_name);
            return;
        }
    }
    Start(ModJob::Browsing, [](ModsSnapshot& state, std::stop_token) { ShowSources(state); });
}

void ModSession::Install(const std::vector<bool>& chosen) {
    std::vector<ModCandidate> picked;
    for (std::size_t i = 0; i < view.candidates.size() && i < chosen.size(); ++i)
        if (chosen[i]) picked.push_back(view.candidates[i]);
    if (picked.empty()) return;
    Start(ModJob::Installing, [this, picked = std::move(picked)](ModsSnapshot& state, std::stop_token stop) {
        InstallPicked(state, picked, stop);
    });
}

void ModSession::InstallPicked(ModsSnapshot& state, const std::vector<ModCandidate>& picked,
                               std::stop_token stop) {
    state.candidates.clear();
    state.updated = false;
    state.save = false;
    std::string detail;
    if (picked.size() == 1 && IsLonePlugin(state.origin.archive) && state.archive_volumes.size() == 1) {
        // Not an archive: the file itself is the plugin.
        auto records = library.Load(Now());
        state.error = library.InstallFile(Utf8Path(state.archive_volumes.front()), picked.front(), state.origin,
                                          records, Now(), detail);
        state.installed = state.error == ModError::None ? 1 : 0;
        if (state.error != ModError::None)
            LOG_WARNING(Frontend, "Mods: plugin not installed: {}", detail);
        else
            LOG_INFO(Frontend, "Mods: installed the plugin {}", state.origin.archive);
        if (state.error == ModError::None && !state.replace.empty()) {
            state.error = library.Replace(records, state.replace, records.front().folder);
            state.updated = state.error == ModError::None;
        }
    } else {
        const auto open = [&](std::size_t inner) {
            return OpenVolumes(inner == 0 ? state.archive_volumes : state.inner.at(inner - 1));
        };
        auto volumes = open(picked.front().inner);
        if (volumes.empty()) {
            state.error = ModError::Unavailable;
        } else if (picked.front().save) {
            // A save goes over the game's own: one of them, even when several were ticked.
            state.error = library.InstallSave(volumes, picked.front(), stop,
                                              [this](std::uint64_t d, std::uint64_t t) { done = d; total = t; },
                                              detail);
            state.save = state.error == ModError::None;
            state.installed = state.save ? 1 : 0;
            if (state.save)
                LOG_INFO(Frontend, "Mods: installed a save from {}", state.origin.archive);
            else
                LOG_WARNING(Frontend, "Mods: save not installed: {}", detail);
        } else {
            auto records = library.Load(Now());
            state.installed = 0;
            // Mods of the same archive follow each other; each archive inside is opened in turn.
            for (auto first = picked.begin(); first != picked.end() && state.error == ModError::None;) {
                const auto last = std::find_if(first, picked.end(),
                                               [&](const ModCandidate& c) { return c.inner != first->inner; });
                if (first != picked.begin()) volumes = open(first->inner);
                if (volumes.empty()) {
                    state.error = ModError::Unavailable;
                    break;
                }
                std::size_t installed = 0;
                state.error = library.Install(volumes, {first, last}, state.origin, records, Now(), stop,
                                              [this](std::uint64_t d, std::uint64_t t) { done = d; total = t; },
                                              installed, detail);
                state.installed += installed;
                first = last;
            }
            if (state.error != ModError::None)
                LOG_WARNING(Frontend, "Mods: install stopped after {} of {}: {}", state.installed,
                            picked.size(), detail);
            else
                LOG_INFO(Frontend, "Mods: installed {} from {}", picked.size(), state.origin.archive);
            // An update takes the old mod's place with the first mod it installed (the newest
            // installs go on top, so that one sits below the others it brought).
            if (state.error == ModError::None && !state.replace.empty() && state.installed > 0) {
                state.error = library.Replace(records, state.replace, records[state.installed - 1].folder);
                state.updated = state.error == ModError::None;
                LOG_INFO(Frontend, "Mods: {} updated", state.replace);
            }
        }
    } // The archive closes before it may be deleted.
    ReportProblem(state,
                  !picked.empty() && picked.front().save ? std::string{"save not installed"}
                                      : fmt::format("install stopped after {} of {}", state.installed, picked.size()),
                  detail, picked, {});
    if (!state.downloaded.empty() && !KeepDownload(state.error)) {
        std::error_code ec;
        fs::remove(Utf8Path(state.downloaded), ec);
    }
    ClearInner(state);
    state.downloaded.clear();
    state.replace.clear();
    state.origin_name.clear();
    Reload(state);
    RaiseFramework(state);
}

void ModSession::ReportProblem(const ModsSnapshot& state, std::string_view what, std::string_view detail,
                               const std::vector<ModCandidate>& picked, const std::vector<ArchiveItem>& items) {
    // A cancel, a full console or a USB drive pulled out tell nothing about the mod.
    if (state.error == ModError::None || state.error == ModError::Cancelled || state.error == ModError::Space ||
        state.error == ModError::Unavailable)
        return;
    const auto& origin = state.origin;
    std::string text = fmt::format("{}: {}\narchive: {} ({}", what, ErrorName(state.error), origin.archive,
                                   SourceName(origin.kind));
    if (origin.mod_id != 0) text += fmt::format(" #{}", origin.mod_id);
    if (!origin.version.empty()) text += ", version " + origin.version;
    text += ")\n";
    if (!detail.empty()) text += fmt::format("detail: {}\n", detail);
    // The longest path the install makes, as Windows counts it from the drive: a folder of the
    // longest name a mod gets, then the file's path inside the mod.
    const auto folder = library.FolderPath(std::string(ModFolderBytes, 'x')).native().size() + 1;
    std::size_t longest = 0;
    std::string longest_path;
    for (const auto& candidate : picked) {
        for (const auto& file : candidate.files) {
            const auto length = folder + Utf8Path(file.to).native().size();
            if (length > longest) {
                longest = length;
                longest_path = file.to;
            }
        }
    }
    if (longest != 0) text += fmt::format("longest path: {} chars (mod folder + {})\n", longest, longest_path);
    if (!items.empty()) {
        text += fmt::format("{} files, the first:\n", items.size());
        for (std::size_t i = 0; i < items.size() && i < 20; ++i) text += "  " + items[i].path + '\n';
    }
    std::vector<ModRecord> records;
    for (const auto& mod : state.mods) records.push_back(mod.record);
    LOG_INFO(Frontend, "Mods: reporting the problem: {}", what);
    ErrorReport::ModProblem(title_id, game_name, std::move(text), std::move(records));
}

const std::vector<std::string>& ModSession::RomFsTop() {
    if (!romfs_top)
        romfs_top = GameRomFsTop(game_path, DefaultModPaths().data / "romfs" / (TitleFolder(title_id) + ".txt"));
    return *romfs_top;
}

LayoutPlan ModSession::PlanArchive(const std::vector<ArchiveItem>& items, const std::string& archive_name) {
    auto plan = PlanLayout(items, TitleFolder(title_id), archive_name, RomFsTop(), HasLoader());
    // ARCropolis' game keeps its files packed: none has a place in the RomFS by its name.
    if (!plan.candidates.empty() || plan.need != ModNeed::None || title_id == ArcropolisTitle) return plan;
    // Archives inside it are looked into instead: the game's whole RomFS takes a while to list.
    if (std::any_of(items.begin(), items.end(), [](const ArchiveItem& item) { return IsArchiveName(item.path); }))
        return plan;
    if (!romfs_files) romfs_files = GameRomFsFiles(game_path);
    return PlanByName(items, archive_name, *romfs_files);
}

LayoutPlan ModSession::PlanInner(ModsSnapshot& state, const std::vector<ArchiveItem>& items, std::stop_token stop) {
    constexpr std::size_t MaxArchives = 16;
    constexpr std::uint64_t Margin = 256ull << 20;
    std::vector<FolderFile> files;
    for (const auto& item : items)
        if (const auto name = item.path.substr(item.path.rfind('/') + 1); !name.starts_with('.'))
            files.push_back({item.path, item.path});
    auto archives = GroupArchives(files);
    if (archives.empty()) return {};
    if (archives.size() > MaxArchives) archives.resize(MaxArchives);

    // Numbered names: theirs can be long or repeat, and reading an archive does not need them.
    const auto folder = InnerFolder();
    std::vector<LayoutFile> wanted;
    std::uint64_t bytes = 0;
    for (std::size_t i = 0; i < archives.size(); ++i) {
        auto& paths = state.inner.emplace_back();
        for (const auto& volume : archives[i].volumes) {
            const auto item = std::find_if(items.begin(), items.end(),
                                           [&](const ArchiveItem& it) { return it.path == volume; });
            const auto to = std::to_string(i) + '/' + std::to_string(paths.size());
            wanted.push_back({volume, to, item->size});
            bytes += item->size;
            paths.push_back(Utf8(folder / to));
        }
    }
    const auto free = library.FreeSpace();
    if (free < Margin || bytes > free - Margin) {
        state.inner.clear();
        state.error = ModError::Space;
        return {};
    }
    std::string detail;
    std::error_code ec;
    fs::remove_all(folder, ec);
    {
        auto volumes = OpenVolumes(state.archive_volumes);
        const auto error = volumes.empty() ? ModError::Unavailable
                                           : FromArchiveError(ExtractArchive(volumes, wanted, folder, free - Margin,
                                                                             stop, {}, &detail));
        if (error != ModError::None) {
            LOG_WARNING(Frontend, "Mods: cannot extract the archives inside: {}", detail);
            ClearInner(state);
            state.error = error;
            return {};
        }
    }

    LayoutPlan plan;
    ModError failed{};
    std::size_t with_mods = 0;
    for (std::size_t i = 0; i < archives.size() && !stop.stop_requested(); ++i) {
        const auto name = archives[i].name.substr(archives[i].name.rfind('/') + 1);
        auto volumes = OpenVolumes(state.inner[i]);
        const auto listing = volumes.empty() ? ArchiveListing{ArchiveError::Unreadable, {}, {}, "cannot open"}
                                             : ListArchive(volumes, stop);
        if (listing.error != ArchiveError::None) {
            LOG_WARNING(Frontend, "Mods: cannot read {} inside the archive: {}", name, listing.detail);
            if (failed == ModError::None) failed = FromArchiveError(listing.error);
            continue;
        }
        auto found = PlanArchive(listing.items, name);
        LOG_INFO(Frontend, "Mods: {} inside the archive has {} files, {} mods", name, listing.items.size(),
                 found.candidates.size());
        if (plan.need == ModNeed::None) plan.need = found.need;
        if (!found.candidates.empty()) ++with_mods;
        for (auto& candidate : found.candidates) {
            candidate.inner = i + 1;
            plan.candidates.push_back(std::move(candidate));
        }
    }
    if (stop.stop_requested()) {
        plan.candidates.clear();
        failed = ModError::Cancelled;
    }
    if (plan.candidates.empty()) {
        ClearInner(state);
        state.error = failed;
        return plan;
    }
    // Variants packed one per archive often have the same folders inside: the archive tells them apart.
    if (with_mods > 1) {
        for (auto& candidate : plan.candidates) {
            const auto& shown = archives[candidate.inner - 1].name;
            auto name = shown.substr(shown.rfind('/') + 1);
            name.resize(std::min(name.rfind('.'), name.size()));
            if (name != candidate.name) candidate.name = name + " \xC2\xB7 " + candidate.name;
        }
    }
    plan.need = ModNeed::None;
    return plan;
}

void ModSession::InstallDownload(FinishedDownload download) {
    Start(ModJob::Installing, [this, download = std::move(download)](ModsSnapshot& state, std::stop_token stop) {
        const auto& request = download.request;
        state.archive = Utf8ToUtf16(request.title);
        state.archive_volumes = {Utf8(download.file)};
        state.candidates.clear();
        ClearInner(state);
        state.origin = request.source;
        state.origin_name = request.name;
        state.replace = request.replace;
        state.downloaded = Utf8(download.file);
        state.installed = 0;
        if (IsLonePlugin(request.source.archive)) {
            ModCandidate plugin;
            plugin.name = request.name;
            plugin.files = {{request.source.archive, "romfs/skyline/plugins/" + request.source.archive, request.size}};
            plugin.parts = Plugin;
            plugin.bytes = request.size;
            InstallPicked(state, {plugin}, stop);
            return;
        }
        const auto forget = [&] {
            std::error_code ec;
            fs::remove(download.file, ec);
            state.downloaded.clear();
            state.replace.clear();
        };
        ArchiveListing listing;
        {
            auto volumes = OpenVolumes(state.archive_volumes);
            if (volumes.empty()) {
                state.error = ModError::Unavailable;
                return;
            }
            listing = ListArchive(volumes, stop);
        }
        if (listing.error != ArchiveError::None) {
            LOG_WARNING(Frontend, "Mods: cannot read the download {}: {}", request.key, listing.detail);
            state.error = FromArchiveError(listing.error);
            ReportProblem(state, "cannot read the download", listing.detail, {}, {});
            if (!KeepDownload(state.error)) forget();
            return;
        }
        auto plan = PlanArchive(listing.items, request.source.archive);
        if (plan.candidates.empty() && plan.need == ModNeed::None) plan = PlanInner(state, listing.items, stop);
        LOG_INFO(Frontend, "Mods: download {} has {} files, {} mods", request.key, listing.items.size(),
                 plan.candidates.size());
        if (plan.candidates.empty()) {
            for (std::size_t i = 0; i < listing.items.size() && i < 12; ++i)
                LOG_INFO(Frontend, "Mods:   {}", listing.items[i].path);
            if (state.error == ModError::None) state.error = NothingIn(plan);
            ReportProblem(state, "nothing in the download installs", {}, {}, listing.items);
            if (!KeepDownload(state.error)) forget();
            return;
        }
        NameAfter(plan.candidates, request.name);
        // A save replaces the player's: it waits for them to say so, as several mods do.
        if (plan.candidates.size() == 1 && !plan.candidates.front().save) {
            InstallPicked(state, plan.candidates, stop);
            return;
        }
        // Several mods in it: the player picks, as with an archive from a folder.
        state.candidates = std::move(plan.candidates);
    });
}

void ModSession::Dismiss() {
    if (Busy()) return;
    if (!view.downloaded.empty()) {
        std::error_code ec;
        fs::remove(Utf8Path(view.downloaded), ec);
    }
    ClearInner(view);
    view.candidates.clear();
    view.downloaded.clear();
    view.replace.clear();
    view.origin_name.clear();
}

void ModSession::Cancel() {
    if (Busy()) worker.request_stop();
}

void ModSession::AddFolder(const winrt::Windows::Storage::StorageFolder& folder) {
    Start(ModJob::Browsing, [folder](ModsSnapshot& state, std::stop_token stop) {
        const auto path = MakeStoragePath(RememberContentFolder(folder));
        state.files = FolderRows(BrowseStorageFolder(path, stop, IsArchiveName));
        state.folder = path;
        state.folder_name = std::wstring{folder.Name()};
    });
}

} // namespace Jadyx::Mods
