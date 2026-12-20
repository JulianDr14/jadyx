// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/frontend/applets/error.h"
#include "core/guest_messages.h"

namespace Core::Frontend {

ErrorApplet::~ErrorApplet() = default;

void DefaultErrorApplet::Close() const {}

// No one sees these: close at once, as OK would, or the game waits for an applet that never
// exits.
void DefaultErrorApplet::ShowError(Result error, FinishedCallback finished) const {
    LOG_CRITICAL(Service_Fatal, "Application requested error display: {:04}-{:04} (raw={:08X})",
                 error.GetModule(), error.GetDescription(), error.raw);
    if (Core::HasGuestMessageListener()) {
        Core::SendGuestMessage("dialog", fmt::format("error {:04}-{:04}\n", 2000 + static_cast<u32>(error.GetModule()), error.GetDescription()));
    }
    finished();
}

void DefaultErrorApplet::ShowErrorWithTimestamp(Result error, std::chrono::seconds time,
                                                FinishedCallback finished) const {
    LOG_CRITICAL(
        Service_Fatal,
        "Application requested error display: {:04X}-{:04X} (raw={:08X}) with timestamp={:016X}",
        error.GetModule(), error.GetDescription(), error.raw, time.count());
    finished();
}

void DefaultErrorApplet::ShowCustomErrorText(Result error, std::string main_text,
                                             std::string detail_text,
                                             FinishedCallback finished) const {
    LOG_CRITICAL(Service_Fatal,
                 "Application requested custom error with error_code={:04X}-{:04X} (raw={:08X})",
                 error.GetModule(), error.GetDescription(), error.raw);
    LOG_CRITICAL(Service_Fatal, "    Main Text: {}", main_text);
    LOG_CRITICAL(Service_Fatal, "    Detail Text: {}", detail_text);
    if (Core::HasGuestMessageListener()) {
        Core::SendGuestMessage("dialog", main_text + '\n' + detail_text + '\n');
    }
    finished();
}

} // namespace Core::Frontend
