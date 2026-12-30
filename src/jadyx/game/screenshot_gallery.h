// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The screenshots saved from the in-game menu (game_screenshot.h), as Jadyx Portal lists,
// downloads and deletes them.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Jadyx {

struct ScreenshotFile {
    std::string name;
    std::uint64_t bytes{};
};

/// Where the in-game menu saves screenshots. Throws winrt::hresult_error like any WinRT call.
[[nodiscard]] std::filesystem::path ScreenshotFolder();

/// "jadyx_YYYY-MM-DD_HH-MM-SS.png" or the same with "_N", as SaveScreenshot names them. Nothing
/// else in the folder is listed, read or deleted, so a name never leads out of it.
[[nodiscard]] bool IsScreenshotName(std::string_view name);

/// The screenshots of one folder. Safe from any thread.
class ScreenshotGallery {
public:
    explicit ScreenshotGallery(std::filesystem::path folder);

    /// Newest first; empty when the folder does not exist yet.
    [[nodiscard]] std::vector<ScreenshotFile> List() const;
    /// The PNG itself, or nothing when there is no such screenshot or it can't be read.
    [[nodiscard]] std::optional<std::string> Read(std::string_view name) const;
    /// A small JPEG for a list, or nothing when the screenshot is missing or damaged.
    [[nodiscard]] std::optional<std::string> Thumbnail(std::string_view name) const;
    /// Returns an error word, empty on success: "name", "missing" or "disk".
    [[nodiscard]] std::string Remove(std::string_view name) const;

private:
    std::filesystem::path folder;
};

} // namespace Jadyx
