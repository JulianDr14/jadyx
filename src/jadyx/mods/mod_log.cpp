// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/mods/mod_log.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <string_view>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/guest_messages.h"
#include "jadyx/mods/mod_framework.h"
#include "jadyx/mods/mod_installer.h"
#include "jadyx/mods/mod_manifest.h"
#include "jadyx/mods/mod_settings.h"
#include "jadyx/storage/atomic_file.h"

namespace Jadyx::Mods::ModLog {
namespace {
namespace fs = std::filesystem;

constexpr std::size_t HeadBytes = 10u << 10;
constexpr std::size_t TailBytes = 12u << 10;
constexpr std::size_t CrashBytes = 8u << 10;
/// A plugin that prints without end must not fill the disk.
constexpr std::uint64_t MaxFile = 8u << 20;

std::mutex mutex;
bool active{};
Report session;
std::ofstream file;
std::string last_source;
std::array<std::string, 2> user_ids;
fs::file_time_type started;

fs::path CrashFile() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir) / "ultimate" / "ozone" / "crash_report.txt";
}

void HideUser(std::string& text) {
    for (const auto& id : user_ids) {
        if (id.size() < 8) continue; // A short number is not worth taking out of every line.
        for (auto at = text.find(id); at != std::string::npos; at = text.find(id, at)) text.replace(at, id.size(), "<id>");
    }
}

void Receive(std::string_view source, std::string_view text) {
    if (text.empty()) return;
    std::string line;
    const std::scoped_lock lock{mutex};
    if (!active) return;
    // The log comes as it was sent; what comes from elsewhere says so.
    const bool log = source == "log";
    if (!log || last_source != source) line = "[" + std::string{source} + "] ";
    last_source = source;
    line += text;
    if (!log && line.back() != '\n') line += '\n';
    HideUser(line);
    if (file && session.bytes < MaxFile) file.write(line.data(), static_cast<std::streamsize>(line.size())).flush();
    session.bytes += line.size();
    const auto room = HeadBytes - session.head.size();
    session.head.append(line, 0, room);
    if (line.size() <= room) return;
    session.tail.append(line, room);
    if (session.tail.size() > TailBytes * 2) session.tail.erase(0, session.tail.size() - TailBytes);
}

} // namespace

bool Start(std::uint64_t title_id, std::array<std::uint64_t, 2> user) {
    Clear();
    const auto paths = DefaultModPaths();
    if (!HasPluginLoader(paths.load, Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir), TitleFolder(title_id),
                         DisabledFolders(paths, title_id)))
        return false;
    {
        const std::scoped_lock lock{mutex};
        if (const auto text = ReadWholeFile(paths.data / (TitleFolder(title_id) + ".json")))
            if (auto mods = ParseManifest(*text)) session.mods = std::move(*mods);
        const auto folder = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir);
        std::error_code ec;
        fs::rename(folder / "jadyx_mods.txt", folder / "jadyx_mods_old.txt", ec);
        file.open(folder / "jadyx_mods.txt", std::ios::binary | std::ios::trunc);
        for (const auto& mod : session.mods)
            file << (mod.enabled ? "on   " : "off  ") << mod.name << " | " << mod.source.archive << ' '
                 << mod.source.version << '\n';
        file << '\n' << std::flush;
        user_ids = {std::to_string(user[0]), std::to_string(user[1])};
        started = fs::file_time_type::clock::now();
        active = true;
    }
    Core::SetGuestMessageListener(Receive);
    LOG_INFO(Frontend, "Mods: the game runs with a plugin loader; its log goes to jadyx_mods.txt");
    return true;
}

void Detach() {
    Core::SetGuestMessageListener(nullptr);
    const std::scoped_lock lock{mutex};
    file.close();
}

std::optional<Report> Describe() {
    const std::scoped_lock lock{mutex};
    if (!active) return std::nullopt;
    Report report = session;
    if (report.tail.size() > TailBytes) report.tail.erase(0, report.tail.size() - TailBytes);
    std::error_code ec;
    if (const auto written = fs::last_write_time(CrashFile(), ec); !ec && written >= started) {
        report.crash = ReadWholeFile(CrashFile()).value_or("");
        if (!ReportsCrash(report.crash)) report.crash.clear(); // The header every boot gets.
        if (report.crash.size() > CrashBytes) report.crash.resize(CrashBytes);
        HideUser(report.crash);
    }
    return report;
}

void Clear() {
    Detach();
    const std::scoped_lock lock{mutex};
    active = false;
    session = {};
    last_source.clear();
}

} // namespace Jadyx::Mods::ModLog
