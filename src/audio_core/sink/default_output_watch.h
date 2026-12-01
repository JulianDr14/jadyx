// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>

namespace AudioCore::Sink {

/// Calls `on_change` whenever the system's default audio output changes, for example when a
/// headset is plugged into or pulled out of a controller. The call comes from a system thread and
/// must only flag work for the sink's own threads. No call starts after destruction returns.
class DefaultOutputWatch {
public:
    explicit DefaultOutputWatch(std::function<void()> on_change);
    ~DefaultOutputWatch();

    DefaultOutputWatch(const DefaultOutputWatch&) = delete;
    DefaultOutputWatch& operator=(const DefaultOutputWatch&) = delete;

private:
    struct State;
    std::shared_ptr<State> state;
};

} // namespace AudioCore::Sink
