// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The log of a game that runs with a plugin loader: what the loader, ARCropolis and the other
// plugins print, the error dialogs they open and the loader's crash report. It goes to
// jadyx_mods.txt beside the app's other logs (the previous game's is kept as jadyx_mods_old.txt)
// and, shortened, into the error report of the session (network/error_report.h). Games without a
// loader are not listened to.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "jadyx/mods/mod_model.h"

namespace Jadyx::Mods::ModLog {

/// What an error report tells about the mods of a session.
struct Report {
    std::vector<ModRecord> mods; ///< In priority order.
    std::string head;            ///< The first text logged: the loader's and the plugins' start.
    std::string tail;            ///< The last text, when it did not all fit in `head`.
    std::uint64_t bytes{};       ///< All that was logged; 0 when the loader never ran.
    std::string crash;           ///< The crash report the loader wrote this session.
};

/// Starts listening when `title_id` runs with a loader; true when it does. `user` is the playing
/// user's id as the guest sees it: the logs name a folder after it, which is left out of them.
bool Start(std::uint64_t title_id, std::array<std::uint64_t, 2> user);

/// Detaches from the guest, before it is torn down. What was logged stays for Describe.
void Detach();

/// The running or just ended session; nullopt when it has no loader.
std::optional<Report> Describe();

/// Forgets the session.
void Clear();

} // namespace Jadyx::Mods::ModLog
