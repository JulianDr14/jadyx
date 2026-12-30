// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <windows.h>
#include <appmodel.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <mutex>
#include <set>
#include <stdexcept>
#include <vector>

#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/pulse_store.h"
#include "common/pulse_version.h"
#include "core/core.h"
#include "core/pulse_checkpoint.h"
#include "jadyx/i18n/localization.h"
#include "jadyx/pulse/pulse_sessions.h"
#include "jadyx/settings/system_settings.h"
#include "jadyx/settings/uwp_system_settings.h"
#include "jadyx/storage/storage_location.h"

#pragma comment(lib, "bcrypt.lib")

namespace Jadyx::PulseSessions {
namespace {

// The most a restore decodes, as the test bench (the emulated DRAM and the process metadata).
constexpr std::uint64_t DecodedLimit = 5120ULL << 20;
// Long enough for the calls already in the kernel to return; a game that never gets there is
// left without a session rather than kept waiting at the menu.
constexpr auto CaptureBudget = std::chrono::seconds{3};
// The renderer never knowingly leaves less than this free (D3D12 HeadroomTracker::RESERVE); a save
// that would take the app below it is abandoned before the platform ends the app.
constexpr std::uint64_t MemoryFloor = 64ULL << 20;
// What a save adds on top: one image's readback at a time (16 MiB at 1080p), the writer's
// blocks and the heap it leaves behind (+30 MiB measured), with margin.
constexpr std::uint64_t SavePeak = 64ULL << 20;
// How often a save looks at the headroom again while it writes.
constexpr std::uint64_t MemoryCheckStep = 64ULL << 20;

std::array<std::uint8_t, 32> Sha256(std::span<const std::uint8_t> data) {
    std::array<std::uint8_t, 32> digest{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(data.data()),
                   static_cast<ULONG>(data.size()), digest.data(),
                   static_cast<ULONG>(digest.size())) != 0) {
        throw std::runtime_error("Pulse: SHA-256 failed");
    }
    return digest;
}

std::array<std::uint8_t, 32> Sha256(std::string_view text) {
    return Sha256({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

// The Pulse version, not the build: a new build keeps the sessions it still reads.
std::array<std::uint8_t, 32> Revision() {
    return Common::Pulse::RevisionOf(Common::Pulse::CurrentVersion);
}

// One slot per game file: the library's homebrew have no title id, and two dumps of one game are
// two games to the player.
std::uint64_t Slot(std::string_view launch_path) {
    const auto digest = Sha256(launch_path);
    std::uint64_t slot;
    std::memcpy(&slot, digest.data(), sizeof(slot));
    return slot;
}

// Who hears the publication steps of the save in progress (Save sets it).
const std::function<void(const char*)>* save_phase{};

void ReportStep(Common::Pulse::PublishStep step) {
    if (!save_phase || !*save_phase) return;
    using enum Common::Pulse::PublishStep;
    switch (step) {
    case Write: (*save_phase)("write"); break;
    case Verify: (*save_phase)("verify"); break;
    case Sync: (*save_phase)("sync"); break;
    case Replace: (*save_phase)("replace"); break;
    default: break;
    }
}

// Every app of the console can open D:, and each installed Jadyx prunes the sessions it cannot
// read: a folder per package keeps a beta from deleting the release's.
std::filesystem::path DeveloperSessions() {
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1]{};
    UINT32 length = static_cast<UINT32>(std::size(family));
    if (GetCurrentPackageFamilyName(&length, family) != ERROR_SUCCESS) return {};
    return DeveloperFiles() / L"Jadyx" / L"pulse" / family;
}

// One Store owns each folder for the whole process (pulse_store.h): LocalState's, always there,
// and D:'s while Dev Mode's storage is. The console caps the first for all its apps together and a
// session takes up to a few GiB, so new ones go to D: when they fit.
Common::Pulse::Store& InternalSessions() {
    static Common::Pulse::Store store{
        Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "pulse" / "sessions",
        Common::Pulse::DefaultQuota, ReportStep};
    return store;
}

Common::Pulse::Store* DeveloperStore() {
    static const auto folder = DeveloperSessions();
    if (folder.empty() || !DeveloperStorageAvailable()) return nullptr;
    static Common::Pulse::Store store{folder, Common::Pulse::DefaultQuota, ReportStep};
    return &store;
}

std::vector<Common::Pulse::Store*> Stores() {
    std::vector<Common::Pulse::Store*> stores{&InternalSessions()};
    if (auto* developer = DeveloperStore()) stores.push_back(developer);
    return stores;
}

struct Stored {
    Common::Pulse::Store* store;
    Common::Pulse::Entry entry;
};

/// The sessions of both folders, the newest first.
std::vector<Stored> All() {
    std::vector<Stored> all;
    for (auto* store : Stores())
        for (auto& entry : store->List()) all.push_back({store, std::move(entry)});
    std::stable_sort(all.begin(), all.end(),
                     [](const Stored& a, const Stored& b) { return a.entry.modified > b.entry.modified; });
    return all;
}

/// A game keeps one session: `kept`'s folder has it now, and an older one elsewhere must never
/// come back after it. A failed delete is harmless while the newer one lives, and Prune retries.
void DropOthers(const Common::Pulse::Store& kept, std::string_view key) {
    for (auto* store : Stores()) {
        if (store == &kept) continue;
        try {
            store->Discard(key);
        } catch (...) {
        }
    }
}

/// Where a session of up to `bytes` goes.
Common::Pulse::Store& StoreFor(std::uint64_t bytes) {
    if (auto* developer = DeveloperStore()) {
        std::error_code ec;
        const auto folder = DeveloperSessions();
        std::filesystem::create_directories(folder, ec);
        const auto space = ec ? std::filesystem::space_info{} : std::filesystem::space(folder, ec);
        const auto reserve = StorageReserveFor(folder);
        if (!ec && space.available > reserve && space.available - reserve >= bytes) return *developer;
    }
    return InternalSessions();
}

/// The session of `identity` this build can resume.
std::optional<Stored> Resumable(const Common::Pulse::Identity& identity) {
    const auto key = Common::Pulse::StorageKey(identity);
    for (auto& stored : All()) {
        const auto& entry = stored.entry;
        if (entry.key != key || entry.state != Common::Pulse::EntryState::Available) continue;
        // Only the newest: an older one would take the game back.
        if (entry.header_valid && Common::Pulse::Compatible(entry.identity, identity)) return std::move(stored);
        return std::nullopt;
    }
    return std::nullopt;
}

std::mutex notice_mutex;
std::string notice;

} // namespace

bool Enabled() {
    return LoadSystemSettings().pulse_sessions;
}

Common::Pulse::Identity IdentityFor(std::string_view launch_path, std::span<const std::uint8_t, 16> user,
                                    std::uint64_t file_size, std::uint64_t application,
                                    std::uint32_t version, std::span<const std::uint8_t, 8> build_id) {
    Common::Pulse::Identity identity{};
    identity.program_id = Slot(launch_path);
    std::copy(user.begin(), user.end(), identity.user.begin());
    std::vector<std::uint8_t> content;
    const auto put = [&](const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        content.insert(content.end(), bytes, bytes + size);
    };
    put(&file_size, sizeof(file_size));
    put(&application, sizeof(application));
    put(&version, sizeof(version));
    put(build_id.data(), build_id.size());
    put(launch_path.data(), launch_path.size());
    identity.content = Sha256(content);
    identity.revision = Revision();
    return identity; // savedata stays zero: normal saves live apart and are never captured.
}

bool CanResume(const Common::Pulse::Identity& identity) {
    return Resumable(identity).has_value();
}

void Resume(Core::System& system, const Common::Pulse::Identity& identity,
            const std::function<void(const Kernel::ProcessLayoutPin&)>& load) {
    const auto stored = Resumable(identity);
    if (!stored) throw std::runtime_error("Pulse: the session is gone");
    Core::Pulse::ProcessRestore restore{system, load};
    stored->store->RestoreAndConsume(Common::Pulse::StorageKey(identity), identity, DecodedLimit,
                                 [&](Common::Pulse::Section section, std::uint64_t offset,
                                     std::span<const std::uint8_t> data) {
                                     restore.Consume(section, offset, data);
                                 });
    DropOthers(*stored->store, Common::Pulse::StorageKey(identity));
    restore.Finish();
}

std::string Save(Core::System& system, const Common::Pulse::Identity& identity,
                 const std::function<std::uint64_t()>& headroom,
                 const std::function<void(const char*)>& phase) {
    save_phase = &phase;
    struct Unset {
        ~Unset() { save_phase = nullptr; }
    } unset;
    try {
        const auto require = [&](std::uint64_t needed) {
            if (headroom && headroom() < needed) {
                throw std::runtime_error("Pulse: not enough free memory to keep the session");
            }
        };
        require(MemoryFloor + SavePeak);
        std::uint32_t retries{};
        const auto checkpoint =
            Core::Pulse::ProcessCheckpoint::CaptureAtBarrier(system, CaptureBudget, retries, phase);
        std::uint64_t next_check = MemoryCheckStep;
        const auto key = Common::Pulse::StorageKey(identity);
        auto& store = StoreFor(checkpoint.MaxEncodedSize());
        store.Publish(key, identity, checkpoint.MaxEncodedSize(), checkpoint.DecodedSize(),
                      [&](Common::Pulse::Writer& writer) { checkpoint.Write(writer); }, {},
                      [&](std::uint64_t written) {
                          if (written < next_check) return;
                          next_check = written + MemoryCheckStep;
                          require(MemoryFloor);
                      });
        DropOthers(store, key);
        return {};
    } catch (const std::exception& e) {
        void(system.Pause());
        std::string reason = e.what();
        if (reason.starts_with("Pulse: ")) reason.erase(0, 7);
        return reason.empty() ? std::string{"unknown"} : reason;
    }
}

void Prune() {
    std::vector<Stored> all;
    try {
        all = All();
    } catch (...) {
        return; // An unreadable folder: nothing is deleted.
    }
    std::set<std::string> newest;
    for (const auto& [store, entry] : all) {
        try {
            // The newest first: a second one of the same game is what a cut save left behind.
            if (entry.state == Common::Pulse::EntryState::Available && !newest.insert(entry.key).second) {
                store->Discard(entry.key);
                continue;
            }
            switch (entry.state) {
            case Common::Pulse::EntryState::Consumed:
                // Already resumed: never restored again, only taking space.
                store->DropConsumed(entry.key);
                break;
            case Common::Pulse::EntryState::UnknownFormat:
                // An archive format this build does not know.
                store->Discard(entry.key);
                break;
            case Common::Pulse::EntryState::Available:
                if (!entry.header_valid) break;
                // An older major.minor, or a build hash from before the version: no build of
                // this Pulse version resumes it again.
                if (const auto version = Common::Pulse::VersionOf(entry.identity.revision);
                    !version || !Common::Pulse::Compatible(*version, Common::Pulse::CurrentVersion)) {
                    store->Discard(entry.key);
                }
                break;
            case Common::Pulse::EntryState::Corrupt:
                break; // May be a passing read failure; the player can still discard it.
            }
        } catch (...) {
            // A failed delete leaves the file; Find shows it as not resumable.
        }
    }
}

std::optional<Kept> Find(std::string_view launch_path) {
    const auto slot = Slot(launch_path);
    std::optional<Kept> kept;
    try {
        for (const auto& [store, entry] : All()) {
            if (entry.state != Common::Pulse::EntryState::Available || !entry.header_valid ||
                entry.identity.program_id != slot) {
                continue;
            }
            const auto version = Common::Pulse::VersionOf(entry.identity.revision);
            const bool readable =
                version && Common::Pulse::Compatible(*version, Common::Pulse::CurrentVersion);
            if (kept && kept->saved >= entry.modified) continue;
            kept = Kept{entry.modified, readable};
        }
    } catch (...) {
        return std::nullopt; // An unreadable folder shows no session; nothing is deleted.
    }
    return kept;
}

bool Discard(std::string_view launch_path) {
    const auto slot = Slot(launch_path);
    try {
        for (const auto& [store, entry] : All()) {
            if (entry.identity.program_id == slot) store->Discard(entry.key);
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::wstring FormatTime(std::filesystem::file_time_type time) {
    const auto system_time = std::chrono::clock_cast<std::chrono::system_clock>(time);
    const std::time_t seconds = std::chrono::system_clock::to_time_t(system_time);
    std::tm local{};
    if (localtime_s(&local, &seconds) != 0) return {};
    wchar_t text[32]{};
    std::wcsftime(text, std::size(text), L"%Y-%m-%d %H:%M", &local);
    return text;
}

void SetNotice(std::string text) {
    std::scoped_lock lock{notice_mutex};
    notice = std::move(text);
}

std::string TakeNotice() {
    std::scoped_lock lock{notice_mutex};
    return std::exchange(notice, {});
}

} // namespace Jadyx::PulseSessions
