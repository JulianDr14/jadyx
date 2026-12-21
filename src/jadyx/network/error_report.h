// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Error reports: when a game ends, the bugs the tracker counted during it (stubs, unimplemented
// functions, unsupported formats, failed calls...) go to the project's collector in the
// background, one line per distinct bug with its count. Nothing runs while the game plays: the
// tracker's counters are already there, and the report is read and sent after the game stopped.
// A report that cannot be sent waits in LocalState/jadyx/reports for the next one sent.
//
// A session that never reaches GameEnded (the app closed by force, suspended and terminated, or
// crashed) still reports: every load sample also rewrites a checkpoint of the running game's
// report there, and the next launch sends it, marked "interrupted" instead of "closed". The
// game's offline mode does not stop reports; it keeps the game off the internet, not the app.
//
// What is sent: the app version, the game's title id, name and version, and for each bug its
// category, source location, count and first message (IPv4 addresses removed). No account, no
// console id, no file paths of the player. With them goes the session's load: memory used against
// the app's limit and the GPU budget, and the CPU and GPU time, as averages and 10 s peaks.
//
// A game that ran with a plugin loader (mods/mod_log.h) always reports, even without bugs: the
// names, archives and versions of its installed mods, and the first and last of what the loader
// and its plugins logged (some 22 KB) with the loader's crash report, and the emulator's file
// warnings and errors of the session (paths, the SD card, mod folders), with the app's own folder
// written as <app>. The same scrubbing applies, and the player's id is left out of it. A mod that
// cannot be installed reports too (ModProblem), with the same mod list.

#include <cstdint>
#include <string>
#include <vector>

#include "common/memory_ceiling.h"
#include "jadyx/mods/mod_model.h"

namespace Jadyx::ErrorReport {

/// Sends, in the background, what earlier runs left: the checkpoint of a session that did not
/// end normally and the reports whose send failed. Once per process; call it at app start.
void SendLeftovers();

/// The game whose bugs the next report holds.
void GameStarted(std::uint64_t title_id, std::string title, std::string version);

/// Takes the ended game's bugs and posts them on a background thread. Returns at once.
void GameEnded();

/// Records the running game's load. Called every 10 s from the session's memory sampler with the
/// limits it already read; reads only the process CPU time and the GPU time counter on top. Also
/// queues the checkpoint of the report, written on the report thread.
void SampleLoad(const Common::MemoryCeilings& ceilings);

/// A mod that could not be installed or read (never a cancel): `text` says what, from where and
/// why, `mods` is the game's list as it stands. Posted in the background to the same collector as
/// the mods' logs, marked "install"; kept for the next report when it cannot be sent.
void ModProblem(std::uint64_t title_id, std::string title, std::string text, std::vector<Mods::ModRecord> mods);

} // namespace Jadyx::ErrorReport
