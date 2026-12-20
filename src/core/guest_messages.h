// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What code running inside the guest says about itself: debug strings, the text of error dialogs
// and the log a plugin loader serves on its TCP port. The frontend listens while a game runs with
// plugins, to keep their log; without a listener this is one relaxed load per message.

#include <functional>
#include <string_view>

namespace Core {

/// `source` is a short fixed name ("debug", "dialog", "log"). Called on guest service threads.
using GuestMessageListener = std::function<void(std::string_view source, std::string_view text)>;

/// Replaces the listener; nullptr detaches it, and returns once no call is in flight.
void SetGuestMessageListener(GuestMessageListener listener);

[[nodiscard]] bool HasGuestMessageListener();

void SendGuestMessage(std::string_view source, std::string_view text);

} // namespace Core
