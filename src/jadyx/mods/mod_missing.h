// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Plugins a mod could not find when the game ran. A mod for ARCropolis with code of its own
// (plugin.nro) can rely on other plugins its author does not ship: when one is missing the mod
// prints its path to the log and goes on without it, or half works. ARCropolis writes when it
// enters and leaves each mod's code, so the log tells which mod asked.

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace Jadyx::Mods {

/// `mod` (its folder under ultimate/mods/) did not find `plugin` (a file name). Both lower-cased,
/// as ModContents lists files.
struct MissingPlugin {
    std::string mod;
    std::string plugin;
    bool operator==(const MissingPlugin&) const = default;
};

/// The missing plugins the log of a session (jadyx_mods.txt) speaks of, each once. A line no mod
/// can be told from is left out.
inline std::vector<MissingPlugin> FindMissingPlugins(std::string_view log) {
    constexpr std::string_view enter = "chainload: entering 'sd:/ultimate/mods/";
    constexpr std::string_view leave = "chainload: exited '";
    constexpr std::string_view folder = "rom:/skyline/plugins/";
    constexpr std::string_view missing = ".nro not found";
    const auto lowered = [](std::string_view text) {
        std::string out{text};
        for (char& c : out)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return out;
    };
    std::vector<MissingPlugin> found;
    std::string mod;
    for (std::size_t start = 0; start < log.size();) {
        const auto end = std::min(log.find('\n', start), log.size());
        const auto line = log.substr(start, end - start);
        start = end + 1;
        if (const auto at = line.find(enter); at != std::string_view::npos) {
            const auto path = line.substr(at + enter.size());
            mod = lowered(path.substr(0, std::min(path.find('/'), path.size())));
            continue;
        }
        if (line.find(leave) != std::string_view::npos) {
            mod.clear();
            continue;
        }
        if (mod.empty()) continue;
        const auto at = line.find(folder);
        if (at == std::string_view::npos) continue;
        const auto rest = line.substr(at + folder.size());
        const auto stop = rest.find(missing);
        if (stop == std::string_view::npos || stop == 0 || rest.substr(0, stop).find('/') != std::string_view::npos)
            continue;
        MissingPlugin entry{mod, lowered(rest.substr(0, stop)) + ".nro"};
        if (std::find(found.begin(), found.end(), entry) == found.end()) found.push_back(std::move(entry));
    }
    return found;
}

} // namespace Jadyx::Mods
