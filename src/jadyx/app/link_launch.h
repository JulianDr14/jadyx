// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Launch links: another app (a frontend) opens jadyx:?game=<full path>&launchOnExit=<uri> to start
// one of the player's games, and Jadyx opens launchOnExit once the player leaves that game.
// Values are percent-decoded; one that holds '&' must send it as %26.

#include <optional>
#include <string>
#include <string_view>

namespace Jadyx {

struct LaunchLink {
    std::wstring game;    ///< Full host path, e.g. E:\switch\game.nsp.
    std::wstring on_exit; ///< Absolute URI to open when the game ends; empty: back to the library.
};

/// Reads a raw jadyx: URI. nullopt when it names no game.
std::optional<LaunchLink> ParseLaunchLink(std::wstring_view raw_uri);

/// The library's identity for the link's game: a jadyx-usb: path inside a games folder the player
/// added, or else the path itself (the library matches its internal games by full path).
std::string LaunchPathForLink(const LaunchLink& link);

/// Same game: launch paths compared without case and with either slash.
bool SameLaunchPath(std::string_view a, std::string_view b);

/// Opens `uri` from the UI thread, pumping its events until the launch is accepted or a few
/// seconds pass. True when the system accepted it.
bool OpenReturnLink(const std::wstring& uri);

} // namespace Jadyx
