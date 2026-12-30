// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstdlib>
#include "jadyx/mods/mod_missing.h"

namespace {
void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::abort();
    }
}
} // namespace

int main() {
    using namespace Jadyx::Mods;
    const auto found = FindMissingPlugins(
        "rom:/skyline/plugins/libearly.nro not found!\n"
        "[x] [diag] chainload: entering 'sd:/ultimate/mods/Some Moveset/plugin.nro' main\n"
        "rom:/skyline/plugins/libA.nro not found! Read the info.toml.\n"
        "[Some Moveset] rom:/skyline/plugins/libb.nro not found!\r\n"
        "rom:/skyline/plugins/libA.nro not found! Read the info.toml.\n"
        "rom:/skyline/plugins/libc.nro loaded\n"
        "[x] [diag] chainload: exited 'sd:/ultimate/mods/Some Moveset/plugin.nro' main\n"
        "rom:/skyline/plugins/liblate.nro not found!\n"
        "[x] [diag] chainload: entering 'sd:/ultimate/mods/Other/plugin.nro' main\n"
        "rom:/skyline/plugins/libA.nro not found!");
    Check(found.size() == 3, "each once, only with a mod");
    Check(found[0] == MissingPlugin{"some moveset", "liba.nro"}, "first");
    Check(found[1] == MissingPlugin{"some moveset", "libb.nro"}, "with the mod's name before");
    Check(found[2] == MissingPlugin{"other", "liba.nro"}, "another mod, no line end");
    Check(FindMissingPlugins("").empty(), "empty log");
    std::puts("mod-missing PASS");
}
