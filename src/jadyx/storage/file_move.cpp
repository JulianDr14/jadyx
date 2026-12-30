// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/file_move.h"

#include <algorithm>
#include <memory>
#include <vector>

#include <windows.h>

#include "common/cityhash.h"

namespace Jadyx {
namespace {
namespace fs = std::filesystem;

constexpr DWORD ChunkSize = 4 << 20;

struct CloseFile {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using File = std::unique_ptr<void, CloseFile>;

File Open(const fs::path& path, DWORD access, DWORD creation, DWORD flags) {
    CREATEFILE2_EXTENDED_PARAMETERS parameters{.dwSize = sizeof(parameters)};
    parameters.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    parameters.dwFileFlags = flags;
    const HANDLE handle = CreateFile2(path.c_str(), access, access & GENERIC_WRITE ? 0 : FILE_SHARE_READ, creation,
                                      &parameters);
    return File{handle == INVALID_HANDLE_VALUE ? nullptr : handle};
}

/// Page aligned, as reads that skip the system's cache need.
struct FreePages {
    void operator()(char* pages) const { VirtualFree(pages, 0, MEM_RELEASE); }
};
using Buffer = std::unique_ptr<char, FreePages>;

/// Reads up to a chunk; false on a failure. 0 bytes is the end of the file.
bool ReadChunk(const File& file, char* buffer, DWORD& got) {
    got = 0;
    return ReadFile(file.get(), buffer, ChunkSize, &got, nullptr) || GetLastError() == ERROR_HANDLE_EOF;
}

std::string CopyAndCheck(const fs::path& from, const fs::path& to, std::uint64_t size, std::stop_token stop,
                         const std::function<void(std::uint64_t)>& advance) {
    const Buffer buffer{static_cast<char*>(VirtualAlloc(nullptr, ChunkSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))};
    if (!buffer) return "disk";
    std::vector<std::uint64_t> hashes;
    {
        const auto source = Open(from, GENERIC_READ, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN);
        const auto target = Open(to, GENERIC_WRITE, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN);
        if (!source) return "missing";
        if (!target) return "disk";
        std::uint64_t copied{};
        for (DWORD got{}, written{};;) {
            if (stop.stop_requested()) return "interrupted";
            if (!ReadChunk(source, buffer.get(), got)) return "disk";
            if (!got) break;
            hashes.push_back(Common::CityHash64(buffer.get(), got));
            if (!WriteFile(target.get(), buffer.get(), got, &written, nullptr) || written != got)
                return GetLastError() == ERROR_DISK_FULL ? "space" : "disk";
            copied += got;
            advance(got);
        }
        if (copied != size) return "disk"; // It changed under the copy.
        // The dates tell the library when the game arrived and the content catalog that a file
        // is still the one it registered.
        FILE_BASIC_INFO dates{};
        if (GetFileInformationByHandleEx(source.get(), FileBasicInfo, &dates, sizeof(dates)))
            SetFileInformationByHandle(target.get(), FileBasicInfo, &dates, sizeof(dates));
        if (!FlushFileBuffers(target.get())) return "disk";
    }
    // From the drive, not from the system's cache, which would only repeat what was written.
    const auto copy = Open(to, GENERIC_READ, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN);
    if (!copy) return "disk";
    std::size_t chunk{};
    for (DWORD got{};; ++chunk) {
        if (stop.stop_requested()) return "interrupted";
        if (!ReadChunk(copy, buffer.get(), got)) return "disk";
        if (!got) break;
        if (chunk >= hashes.size() || Common::CityHash64(buffer.get(), got) != hashes[chunk]) return "disk";
        advance(got);
    }
    return chunk == hashes.size() ? "" : "disk";
}
} // namespace

std::string MoveFiles(std::span<const FileMove> moves, std::uint64_t reserve, std::stop_token stop,
                      const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                      const std::function<bool()>& placed) {
    if (moves.empty()) return {};
    std::error_code ec;
    std::vector<std::uint64_t> sizes;
    std::uint64_t total{};
    for (const auto& move : moves) {
        sizes.push_back(fs::file_size(move.from, ec));
        if (ec) return "missing";
        total += sizes.back();
        if (fs::exists(move.to, ec) || ec) return ec ? "disk" : "exists";
        fs::create_directories(move.to.parent_path(), ec);
        if (ec) return "disk";
    }
    const auto space = fs::space(moves.front().to.parent_path(), ec);
    if (ec) return "disk";
    if (space.available < reserve || space.available - reserve < total) return "space";

    std::vector<fs::path> made; // What an undo deletes: only files this move created.
    const auto undo = [&](std::string error) {
        std::error_code ignored;
        for (const auto& path : made) fs::remove(path, ignored);
        return error;
    };
    std::uint64_t done{};
    const auto advance = [&](std::uint64_t bytes) {
        done += bytes;
        if (progress) progress(done, total * 2);
    };
    for (std::size_t i = 0; i < moves.size(); ++i) {
        auto part = moves[i].to;
        part += UnfinishedMove;
        made.push_back(part);
        if (auto error = CopyAndCheck(moves[i].from, part, sizes[i], stop, advance); !error.empty())
            return undo(std::move(error));
    }
    for (std::size_t i = 0; i < moves.size(); ++i) {
        // Without MOVEFILE_REPLACE_EXISTING: a file that appeared meanwhile is never overwritten.
        if (!MoveFileExW(made[i].c_str(), moves[i].to.c_str(), MOVEFILE_WRITE_THROUGH)) return undo("disk");
        made[i] = moves[i].to;
    }
    bool kept{};
    try {
        kept = !placed || placed();
    } catch (...) {
    }
    if (!kept) return undo("disk");
    bool deleted = true;
    for (const auto& move : moves) {
        fs::remove(move.from, ec);
        deleted &= !ec;
    }
    return deleted ? "" : "original";
}

void DropUnfinishedMoves(const fs::path& folder) {
    std::error_code ec;
    std::vector<fs::path> found;
    for (fs::recursive_directory_iterator it{folder, fs::directory_options::skip_permission_denied, ec}, end;
         !ec && it != end; it.increment(ec)) {
        std::error_code type;
        if (it->path().extension() == UnfinishedMove && it->is_regular_file(type)) found.push_back(it->path());
    }
    for (const auto& path : found) fs::remove(path, ec);
}

} // namespace Jadyx
