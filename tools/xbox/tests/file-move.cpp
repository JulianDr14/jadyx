// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/file_move.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>

namespace fs = std::filesystem;
using namespace Jadyx;

static int failures;
static void Check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
static std::string Read(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, {}};
}
static void Write(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream{path, std::ios::binary} << bytes;
}

int main() {
    const auto base = fs::temp_directory_path() / "jadyx-file-move";
    fs::remove_all(base);
    // Larger than two chunks and not a multiple of a sector, as real dumps are.
    std::string big(9'000'123, '\0');
    std::mt19937 random{7};
    for (auto& c : big) c = static_cast<char>(random());
    const auto from = base / "in" / "sub" / "Game [v0].nsp", small = base / "in" / "b.nro", empty = base / "in" / "c.xci";
    const auto to = base / "out";
    const std::vector<FileMove> moves{{from, to / "sub" / "Game [v0].nsp"}, {small, to / "b.nro"}, {empty, to / "c.xci"}};
    const auto reset = [&] {
        fs::remove_all(base);
        Write(from, big);
        Write(small, "small");
        Write(empty, "");
    };
    const auto untouched = [&] {
        bool none = true;
        if (fs::exists(to))
            for (const auto& entry : fs::recursive_directory_iterator{to}) none &= !entry.is_regular_file();
        return none && Read(from) == big && Read(small) == "small" && fs::exists(empty);
    };

    reset();
    const auto old = fs::last_write_time(from) - std::chrono::hours{100};
    fs::last_write_time(from, old);
    std::uint64_t last{}, total{};
    bool both{}, forward = true;
    auto error = MoveFiles(moves, 0, {}, [&](auto done, auto all) { forward &= done >= last; last = done; total = all; },
                           [&] { both = fs::exists(from) && Read(moves[0].to) == big; return true; });
    Check(error.empty() && Read(moves[0].to) == big && Read(moves[1].to) == "small" && fs::exists(moves[2].to), "every file arrives whole");
    Check(!fs::exists(from) && !fs::exists(small) && !fs::exists(empty), "the originals are deleted");
    Check(both, "originals and copies coexist while the records are updated");
    Check(forward && last == total && total == 2 * (big.size() + 5), "progress covers the copy and its check");
    Check(fs::last_write_time(moves[0].to) == old, "the date is kept");

    reset();
    Check(MoveFiles(moves, 0, {}, {}, [] { return false; }) == "disk" && untouched(), "a refused record undoes the move");
    Check(MoveFiles(moves, 0, {}, {}, []() -> bool { throw 1; }) == "disk" && untouched(), "a throwing record undoes the move");
    Check(MoveFiles(moves, UINT64_MAX, {}, {}, {}) == "space" && untouched(), "no room: nothing starts");
    std::stop_source stop;
    Check(MoveFiles(moves, 0, stop.get_token(), [&](auto done, auto) { if (done > big.size() / 2) stop.request_stop(); }, {}) ==
              "interrupted" && untouched(), "cancelled while copying");
    std::stop_source late;
    Check(MoveFiles(moves, 0, late.get_token(), [&](auto done, auto) { if (done > big.size() + 5000) late.request_stop(); }, {}) ==
              "interrupted" && untouched(), "cancelled while checking");

    Write(moves[1].to, "other");
    Check(MoveFiles(moves, 0, {}, {}, {}) == "exists" && Read(moves[1].to) == "other" && Read(from) == big &&
              !fs::exists(moves[0].to), "a file already there is never replaced");
    fs::remove(moves[1].to);
    fs::remove(small);
    Check(MoveFiles(moves, 0, {}, {}, {}) == "missing" && Read(from) == big && !fs::exists(moves[0].to), "a missing original");

    reset();
    {
        // Something still reads the original: it cannot be deleted, and the copy stays.
        std::ifstream open{from, std::ios::binary};
        const auto locked = MoveFiles(moves, 0, {}, {}, {});
        Check((locked == "original" && fs::exists(from) || locked.empty()) && Read(moves[0].to) == big, "an original in use loses nothing");
    }
    reset();
    Write(to / "sub" / "x.nsp.moving", "half");
    Write(to / "keep.nsp", "whole");
    DropUnfinishedMoves(to);
    DropUnfinishedMoves(base / "absent");
    Check(!fs::exists(to / "sub" / "x.nsp.moving") && Read(to / "keep.nsp") == "whole", "leftovers of a cut move are cleaned");
    fs::remove_all(base);
    std::printf(failures ? "file-move: %d FAILED\n" : "file-move: all checks passed\n", failures);
    return failures != 0;
}
