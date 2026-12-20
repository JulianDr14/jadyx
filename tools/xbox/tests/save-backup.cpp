// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The save backup's fingerprints (save_fingerprint.h): what decides whether a save is copied again.
#include <cstdio>
#include <cstdlib>
#include "jadyx/library/save_fingerprint.h"

int main() {
    using namespace Jadyx::SaveBackup;
    auto check = [](bool ok) { if (!ok) std::abort(); };

    const std::vector<FileStamp> save{{"0/file.bin", 4096, 1000}, {"meta", 12, 1001}};
    const Fingerprint base = MakeFingerprint(save);
    check(base.files == 2 && base.bytes == 4108);
    // The order the folder lists them in does not matter.
    check(MakeFingerprint({save[1], save[0]}) == base);
    // A new write time, size or name is a new save; so is one file more or less.
    check(MakeFingerprint({{"0/file.bin", 4096, 1002}, save[1]}) != base);
    check(MakeFingerprint({{"0/file.bin", 4097, 1000}, save[1]}) != base);
    check(MakeFingerprint({{"0/file.bim", 4096, 1000}, save[1]}) != base);
    check(MakeFingerprint({save[0]}) != base);
    // Names that run into each other are still told apart.
    check(MakeFingerprint({{"ab", 1, 1}, {"c", 1, 1}}) != MakeFingerprint({{"a", 1, 1}, {"bc", 1, 1}}));
    check(MakeFingerprint({}) == (Fingerprint{0, 0, 0xcbf29ce484222325ULL}));

    // The marker file's text, both ways.
    Fingerprint read;
    check(ParseFingerprint(FormatFingerprint(base), read) && read == base);
    check(ParseFingerprint(FormatFingerprint(base) + "\r\n", read) && read == base);
    check(FormatFingerprint({3, 70, 0xabc}) == "3 70 0000000000000abc");
    Fingerprint untouched{9, 9, 9};
    check(!ParseFingerprint("", untouched) && untouched == (Fingerprint{9, 9, 9}));
    check(!ParseFingerprint("3 70", untouched));
    check(!ParseFingerprint("3 70 abc extra", untouched));
    check(!ParseFingerprint("x 70 abc", untouched) && untouched == (Fingerprint{9, 9, 9}));

    std::puts("save backup: fingerprints and marker text PASS");
}
