// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <string_view>

namespace Jadyx {

/// Whether a text is laid out right to left: it has Hebrew or Arabic letters. The page itself is
/// not mirrored, so the painters keep such a text on the side its row gives it.
constexpr bool ReadsRightToLeft(std::wstring_view text) {
    return std::ranges::any_of(text, [](wchar_t c) {
        return (c >= 0x0590 && c <= 0x08ff) || (c >= 0xfb1d && c <= 0xfdff) || (c >= 0xfe70 && c <= 0xfefc);
    });
}

} // namespace Jadyx
