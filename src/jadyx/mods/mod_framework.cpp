// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/mods/mod_framework.h"

#include <algorithm>
#include <system_error>

#include "jadyx/storage/atomic_file.h"

namespace Jadyx::Mods {
namespace {
namespace fs = std::filesystem;

std::string Lowered(std::string_view text) {
    std::string out{text};
    for (auto& c : out) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

} // namespace

bool NeedsFramework(std::span<const FrameworkMod> mods) {
    return std::any_of(mods.begin(), mods.end(), [](const FrameworkMod& mod) {
        return mod.record->enabled && mod.record->source.kind != SourceKind::GitHub &&
               (mod.contents->parts & (SdCard | Plugin)) != 0;
    });
}

bool ReportsCrash(std::string_view report) {
    constexpr std::string_view header = "ozone crash report for this boot";
    if (report.starts_with(header)) report.remove_prefix(header.size());
    return report.find_first_not_of(" \t\r\n") != std::string_view::npos;
}

bool NeedsFrameworkPart(std::span<const FrameworkMod> mods, const FrameworkPart& part) {
    if (!NeedsFramework(mods)) return false;
    if (!part.code_mods_only) return true;
    return std::any_of(mods.begin(), mods.end(), [](const FrameworkMod& mod) {
        if (!mod.record->enabled || mod.record->source.kind == SourceKind::GitHub) return false;
        return std::any_of(mod.contents->listing.begin(), mod.contents->listing.end(), [](const ModFileEntry& file) {
            const auto path = Lowered(file.path);
            return path.starts_with("sdmc/") && (path.ends_with("/plugin.nro"));
        });
    });
}

std::size_t FindFrameworkPart(std::span<const FrameworkMod> mods, const FrameworkPart& part) {
    for (std::size_t i = 0; i < mods.size(); ++i)
        for (const auto& file : mods[i].contents->listing)
            if (file.bytes == part.file_bytes && Lowered(file.path) == part.file) return i;
    return std::string::npos;
}

std::string OlderFrameworkPart(std::span<const FrameworkMod> mods, const FrameworkPart& part) {
    for (const auto& mod : mods) {
        const auto& source = mod.record->source;
        if (source.kind == SourceKind::GitHub && source.archive == part.archive && source.version != part.version)
            return mod.record->folder;
    }
    return {};
}

bool HasPluginLoader(const fs::path& load, const fs::path& sd, const std::string& title_folder,
                     std::span<const std::string> disabled) {
    std::error_code ec;
    if (fs::exists(sd / "atmosphere" / "contents" / title_folder / "exefs" / "subsdk9", ec)) return true;
    for (fs::directory_iterator it{load / title_folder, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto text = it->path().filename().u8string();
        const std::string name{text.begin(), text.end()};
        if (std::find(disabled.begin(), disabled.end(), name) != disabled.end()) continue;
        std::error_code missing;
        if (fs::exists(it->path() / "exefs" / "subsdk9", missing)) return true;
    }
    return false;
}

bool PrepareArcropolis(const fs::path& sd, std::uint64_t user_low, std::uint64_t user_high) {
    const auto folder = sd / "ultimate" / "arcropolis" / "config" / std::to_string(user_low) / std::to_string(user_high);
    std::error_code ec;
    // It reads the mods folder without checking that it is there.
    fs::create_directories(sd / "ultimate" / "mods", ec);
    bool written = true;
    const auto put = [&](const char* name, std::string_view value) {
        written &= WriteFileAtomically(folder / name, value);
    };
    // Without a version it deletes every setting and starts over with its own defaults.
    if (!fs::exists(folder / "version", ec)) {
        put("logging_level", "Info");
        put("presets", "[]");
        put("workspace_list", R"({"Default":"presets"})");
        put("workspace", "Default");
        put("arcadia_help_entry", "");
        put("version", FrameworkParts[1].version);
    }
    if (!fs::exists(folder / "legacy_discovery", ec)) put("legacy_discovery", "");
    fs::remove(folder / "auto_update", ec);
    return written;
}

} // namespace Jadyx::Mods
