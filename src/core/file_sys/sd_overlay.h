// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The emulated SD card with the files of the player's mods on top. A mod that needs files on the
// SD card (a plugin loader's mods, a plugin's data) keeps them in its own sdmc/ folder, so turning
// it off or uninstalling it never touches the card. The guest sees one card:
//  - reads look on the real card first, then in the mods, most important first;
//  - every write goes to the real card; a mod's file opened for writing is copied there first;
//  - of the files that several mods under ultimate/mods/ replace, only the most important mod's is
//    listed: their loader refuses to choose and reports a conflict instead.

#include <vector>

#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys {

/// `sd` with `mods` (the sdmc/ folder of each, most important first) on top; `sd` when there are
/// no mods.
VirtualDir MakeSdOverlay(VirtualDir sd, std::vector<VirtualDir> mods);

} // namespace FileSys
