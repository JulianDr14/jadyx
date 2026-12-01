// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_core/sink/default_output_watch.h"

#include <mutex>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Devices.h>

#include "common/common_types.h"
#include "common/logging.h"

namespace AudioCore::Sink {

struct DefaultOutputWatch::State {
    std::mutex mutex;
    std::function<void()> on_change; ///< Cleared on destruction, under `mutex`.
    winrt::event_token token{};
    bool subscribed{};
};

DefaultOutputWatch::DefaultOutputWatch(std::function<void()> on_change)
    : state{std::make_shared<State>()} {
    using namespace winrt::Windows::Media::Devices;
    state->on_change = std::move(on_change);
    try {
        // The handler owns the state, so an event already in flight during destruction is safe.
        state->token = MediaDevice::DefaultAudioRenderDeviceChanged(
            [shared = state](const winrt::Windows::Foundation::IInspectable&,
                             const DefaultAudioRenderDeviceChangedEventArgs& args) {
                if (args.Role() != AudioDeviceRole::Default) {
                    return;
                }
                LOG_INFO(Service_Audio, "Audio: default output changed; reopening the output");
                std::scoped_lock lock{shared->mutex};
                if (shared->on_change) {
                    shared->on_change();
                }
            });
        state->subscribed = true;
    } catch (const winrt::hresult_error& error) {
        LOG_WARNING(Service_Audio,
                    "Audio: cannot watch the default output (HRESULT {:#010x}); a headset "
                    "change is only noticed when the old output fails",
                    static_cast<u32>(error.code()));
    }
}

DefaultOutputWatch::~DefaultOutputWatch() {
    if (state->subscribed) {
        try {
            winrt::Windows::Media::Devices::MediaDevice::DefaultAudioRenderDeviceChanged(
                state->token);
        } catch (const winrt::hresult_error&) {
        }
    }
    std::scoped_lock lock{state->mutex};
    state->on_change = nullptr;
}

} // namespace AudioCore::Sink
