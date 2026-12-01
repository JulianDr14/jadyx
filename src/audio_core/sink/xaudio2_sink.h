// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include <wrl/client.h>
#include <xaudio2.h>

#include "audio_core/sink/sink.h"
#include "audio_core/sink/surround_layout.h"
#include "common/polyfill_thread.h"

namespace AudioCore::Sink {

class DefaultOutputWatch;

void SetXAudio2ProfileEnabled(bool enabled) noexcept;
std::vector<std::string> ListXAudio2SinkDevices(bool capture);
u32 GetXAudio2Latency();

class XAudio2Sink final : public Sink {
public:
    explicit XAudio2Sink(std::string_view device_id);
    ~XAudio2Sink() override;

    SinkStream* AcquireSinkStream(Core::System& system, u32 system_channels,
                                  const std::string& name, StreamType type) override;
    void CloseStream(SinkStream* stream) override;
    void CloseStreams() override;
    f32 GetDeviceVolume() const override;
    void SetDeviceVolume(f32 volume) override;
    void SetSystemVolume(f32 volume) override;

    bool IsAvailable() const noexcept;
    // Coordinator-only, after parking ADSP and service producers. Stops workers and then the
    // engine, including callbacks; preserves voice queues for a cancelled checkpoint.
    void BeginCheckpoint();
    void EndCheckpoint() noexcept;
    HRESULT FailureResult() const noexcept;
    IXAudio2* Engine() const noexcept;
    /// Sends a 5.1 source voice to the console's speakers (Surround::MapGameSurround).
    HRESULT RouteGameSurround(IXAudio2SourceVoice& voice) const;
    void LogPerformance(std::string_view stream_name, u64 submitted, u64 completed,
                        u64 submit_failures, u64 starvations, u32 min_depth, u32 max_depth);

private:
    class EngineCallback final : public IXAudio2EngineCallback {
    public:
        explicit EngineCallback(XAudio2Sink& owner_) : owner{owner_} {}
        void STDMETHODCALLTYPE OnProcessingPassStart() override {}
        void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
        void STDMETHODCALLTYPE OnCriticalError(HRESULT error) override;

        std::atomic<HRESULT> last_error{S_OK};

    private:
        XAudio2Sink& owner;
    };

    bool Initialize();
    void Shutdown();
    /// Engine, callbacks and mastering voice on the current default output; callers hold `mutex`.
    bool CreateOutput(bool first);
    /// Releases what CreateOutput made; every source voice must be gone. Callers hold `mutex`.
    void DestroyOutput();
    /// Moves every stream to a new engine on the current default output (headset plugged in or
    /// pulled out, output lost). Streams keep a timed silent clock while no output exists.
    bool Rebuild();
    void RequestRebuild() noexcept;
    void RecoveryLoop(std::stop_token stop_token);

    mutable std::mutex mutex;
    std::vector<SinkStreamPtr> sink_streams;
    Microsoft::WRL::ComPtr<IXAudio2> engine;
    IXAudio2MasteringVoice* mastering_voice{};
    Surround::Matrix output_layout; ///< Set by CreateOutput when the games get 5.1.
    /// True whenever no usable engine exists; stream workers read only this, never the pointers.
    std::atomic<bool> failed{true};
    EngineCallback engine_callback{*this};
    std::mutex recovery_mutex;
    std::condition_variable_any recovery_cv;
    bool rebuild_requested{}; ///< Protected by recovery_mutex.
    std::unique_ptr<DefaultOutputWatch> output_watch;
    std::jthread recovery_thread;
    bool initialization_attempted{};
    bool checkpoint_active{};
    bool callback_registered{};
    bool com_initialized{};
    unsigned long com_thread_id{};
};

} // namespace AudioCore::Sink
