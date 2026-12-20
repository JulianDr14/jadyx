// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/guest_messages.h"

#include <atomic>
#include <mutex>
#include <utility>

namespace Core {
namespace {
std::mutex g_mutex;
GuestMessageListener g_listener;
std::atomic<bool> g_listening{false};
} // namespace

void SetGuestMessageListener(GuestMessageListener listener) {
    std::scoped_lock lock{g_mutex};
    g_listening.store(static_cast<bool>(listener), std::memory_order_relaxed);
    g_listener = std::move(listener);
}

bool HasGuestMessageListener() {
    return g_listening.load(std::memory_order_relaxed);
}

void SendGuestMessage(std::string_view source, std::string_view text) {
    if (!HasGuestMessageListener()) return;
    std::scoped_lock lock{g_mutex};
    if (g_listener) g_listener(source, text);
}

} // namespace Core
