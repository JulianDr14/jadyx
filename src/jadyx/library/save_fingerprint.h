// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What identifies a save's contents for the save backup (save_backup.h): file count, bytes and a
// hash of each file's path, size and write time. A copy on the drive stores its save's fingerprint
// in a marker file; the save is copied again only when its fingerprint changes. Pure.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Jadyx::SaveBackup {

struct Fingerprint {
    std::uint64_t files{};
    std::uint64_t bytes{};
    std::uint64_t hash{};
    bool operator==(const Fingerprint&) const = default;
};

struct FileStamp {
    std::string relative; ///< '/'-separated, relative to the save folder.
    std::uint64_t size{};
    std::int64_t write_time{};
};

/// The same files give the same fingerprint in any order.
inline Fingerprint MakeFingerprint(std::vector<FileStamp> files) {
    std::sort(files.begin(), files.end(),
              [](const FileStamp& a, const FileStamp& b) { return a.relative < b.relative; });
    Fingerprint result;
    std::uint64_t hash = 0xcbf29ce484222325ULL; // FNV-1a
    const auto mix = [&hash](const void* data, std::size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
    };
    for (const FileStamp& file : files) {
        // With its terminator: "ab" + "c" never hashes as "a" + "bc".
        mix(file.relative.c_str(), file.relative.size() + 1);
        mix(&file.size, sizeof(file.size));
        mix(&file.write_time, sizeof(file.write_time));
        ++result.files;
        result.bytes += file.size;
    }
    result.hash = hash;
    return result;
}

/// "files bytes hash": decimal, decimal, 16 hex digits.
inline std::string FormatFingerprint(const Fingerprint& fingerprint) {
    char text[64]{};
    std::snprintf(text, sizeof(text), "%llu %llu %016llx",
                  static_cast<unsigned long long>(fingerprint.files),
                  static_cast<unsigned long long>(fingerprint.bytes),
                  static_cast<unsigned long long>(fingerprint.hash));
    return text;
}

/// Reads FormatFingerprint's text (a trailing line break allowed); false leaves `fingerprint`.
inline bool ParseFingerprint(std::string_view text, Fingerprint& fingerprint) {
    const auto take = [&text](std::uint64_t& value, int base) {
        while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
        if (error != std::errc{} || end == text.data()) return false;
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        return true;
    };
    Fingerprint parsed;
    if (!take(parsed.files, 10) || !take(parsed.bytes, 10) || !take(parsed.hash, 16)) return false;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1);
    if (!text.empty()) return false;
    fingerprint = parsed;
    return true;
}

} // namespace Jadyx::SaveBackup
