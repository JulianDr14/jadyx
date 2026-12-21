// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How the error reports tell file problems: which tracked sites are the emulator's file code, and
// how a path in their messages is written so it stays useful without naming the player's folders
// (the app's own folder becomes "<app>", with the path's full length as Windows counts it).

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace Jadyx::ErrorReport {

/// True for a source location ("common/fs/path_util.cpp:240") in the emulator's file code: paths,
/// the SD card, the filesystem service, mod folders.
inline bool IsFileLocation(std::string_view location) {
    std::string normal{location};
    std::replace(normal.begin(), normal.end(), '\\', '/');
    for (const std::string_view prefix : {"common/fs/", "core/file_sys/", "core/hle/service/filesystem/",
                                          "jadyx/mods/", "jadyx/storage/"}) {
        if (normal.starts_with(prefix)) return true;
    }
    return false;
}

/// UTF-16 code units of UTF-8 text: how Windows counts a path's length.
inline std::size_t Utf16Length(std::string_view text) {
    std::size_t units = 0;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if ((byte & 0xC0) != 0x80) units += byte >= 0xF0 ? 2 : 1;
    }
    return units;
}

/// `root` (the app's folder, no trailing separator) in `text` becomes "<app>", and each such path
/// gets " [N chars]", its full length. A path in a log message ends at ", " (the next field) or at
/// the end of the line.
inline std::string AppRelative(std::string_view text, std::string_view root) {
    if (root.size() < 4) return std::string{text};
    std::string out;
    std::size_t i = 0;
    for (auto at = text.find(root); at != std::string_view::npos; at = text.find(root, i)) {
        auto end = std::min(text.find(", ", at), text.find('\n', at));
        if (end == std::string_view::npos) end = text.size();
        out.append(text.substr(i, at - i));
        out += "<app>";
        out.append(text.substr(at + root.size(), end - at - root.size()));
        out += fmt::format(" [{} chars]", Utf16Length(text.substr(at, end - at)));
        i = end;
    }
    out.append(text.substr(i));
    return out;
}

} // namespace Jadyx::ErrorReport
