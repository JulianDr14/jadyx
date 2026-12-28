// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/renderer_d3d12/d3d12_cache_policy.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "common/common_types.h"

namespace D3D12 {

using Microsoft::WRL::ComPtr;

/// Throws std::runtime_error naming the call and the HRESULT when hr is a failure.
void ThrowIfFailed(HRESULT hr, const char* what);

namespace removal_tripwire {
extern std::atomic_bool removal_tripped;
extern std::atomic_bool check_descriptors;
void ReportRemovedAfter(ID3D12Device* device, HRESULT reason, const std::string& what);
} // namespace removal_tripwire

/// Also checks after every descriptor a draw writes ("descriptor_checks=1"). Off by default:
/// GetDeviceRemovedReason enters the kernel, and once per descriptor it was 40% of the draws' CPU
/// time (0.2.59 profile). The check after each submission still catches the removal.
void SetDescriptorRemovalChecks(bool enabled);

/// Removal tripwire: a view, resource or pipeline created with parameters the driver rejects
/// removes the device (DXGI_ERROR_INVALID_CALL) without any other error, and the Xbox driver
/// rejects things the PC one accepts. Called right after such calls, it logs the first one after
/// which the device is gone; describe() (the call and its parameters) only runs then.
template <typename Describe>
void CheckRemovedAfter(ID3D12Device* device, Describe&& describe) {
    if (removal_tripwire::removal_tripped.load(std::memory_order_relaxed)) {
        return;
    }
    if (const HRESULT reason = device->GetDeviceRemovedReason(); FAILED(reason)) {
        removal_tripwire::ReportRemovedAfter(device, reason, describe());
    }
}

/// CheckRemovedAfter for the descriptors written on every draw, only with SetDescriptorRemovalChecks.
template <typename Describe>
void CheckRemovedAfterDescriptor(ID3D12Device* device, Describe&& describe) {
    if (removal_tripwire::check_descriptors.load(std::memory_order_relaxed)) {
        CheckRemovedAfter(device, std::forward<Describe>(describe));
    }
}

/// The D3D12 device, its direct queue and a fence to track queue progress.
///
/// Xbox Series UWP (Dev Mode) exposes feature level 11.0 and shader model <= 6.4 with no Agility SDK,
/// and no public document lists the rest of its caps, so the constructor logs everything the
/// renderer will later depend on (LogCapabilities). That report is the ground truth for the backend.
/// Enables GPU-based validation along with the debug layer (renderer_debug) for devices created
/// from now on. PC only. `deferred` ("debug_layer=gbv_menu"): shaders stay unpatched, so the game
/// runs near debug-layer speed, until ArmGpuBasedValidation(true).
void SetGpuBasedValidation(bool enabled, bool deferred = false);
/// Deferred GPU-based validation only: every command list recorded from the next one on is
/// validated in full (true) or unpatched again (false). Does nothing without it.
void ArmGpuBasedValidation(bool armed);
[[nodiscard]] bool GpuBasedValidationDeferred();
[[nodiscard]] bool GpuBasedValidationArmed();
/// Applies the armed mode of deferred GPU-based validation to list; call after each Reset.
void ApplyGpuBasedValidation(ID3D12GraphicsCommandList* list);

/// Enables DRED auto-breadcrumbs and page-fault tracking for subsequently created devices.
/// Disabled by default because both facilities add measurable runtime overhead; use boot.cfg
/// "dred=1" only while diagnosing a device removal.
void SetDredEnabled(bool enabled);
bool GpuDiagnosticsEnabled();
void TraceGpuOperation(std::string description);
/// Bounded CPU history, independent of driver breadcrumbs. Only populated with dred=1.
/// Returns the entry's sequence number plus one, the token a GPU breadcrumb writes for it, or 0
/// when diagnostics are off.
u64 TraceGpuDetail(std::string_view description);
/// GPU breadcrumbs ("gpu_breadcrumbs=1", with dred=1) for devices created from now on: the GPU
/// writes the detail token of each draw, dispatch, clear and copy to a readback buffer when it
/// starts it and when it finishes it, so a hang report names the command the GPU never finished.
/// DRED keeps no breadcrumbs on the console. A finish marker waits for the work before it, which
/// costs GPU overlap, so this is diagnostic only.
void SetGpuBreadcrumbsEnabled(bool enabled);
/// boot.cfg "hang_draw=<VS hex>:<indices>": the draw a GPU hang report named. Its guest vertex
/// positions are logged the first times it is recorded, and with "hang_skip=1" it is not drawn,
/// to confirm it is the one that hangs. Diagnostic only.
struct HangDraw {
    u64 vertex_shader{};
    u32 indices{};
    bool skip{};
};
void SetHangDraw(u64 vertex_shader, u32 indices, bool skip);
/// boot.cfg "copy_split_kib=N": buffer copies larger than N KiB are recorded as N KiB pieces.
/// "hang_copy_skip=<bytes>": buffer copies of exactly that size are not recorded. Diagnostic.
void SetUploadCopyProbe(u32 split_kib, u64 skip_bytes);
u64 CopySplitBytes();
u64 HangCopySkip();
const HangDraw& GetHangDraw();
/// The breadcrumb buffer's address, 0 without breadcrumbs.
D3D12_GPU_VIRTUAL_ADDRESS GpuBreadcrumbAddress();
void WriteGpuBreadcrumb(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS address,
                        u32 token, bool finished);
/// With dred=1, a DRED breadcrumb context naming what the next GPU commands run (pipeline
/// hashes), so a removal report says which draw the GPU stopped in. No-op otherwise.
class CommandStream;
void MarkGpuCommands(CommandStream* cmd, const char* kind, u64 first, u64 second);
void DumpDeviceDiagnostics(ID3D12Device* device);
/// With dred=1, logs the last `count` recorded command details: what the list held when its
/// Close failed, which the debug layer would name on PC.
void DumpRecentGpuDetails(u64 count);

/// boot.cfg "close_probe=1": every command CommandStream records also goes to two scratch lists,
/// one closed every few commands and one closed just before the real list, so a failing Close
/// is narrowed to the commands that cause it, logged with their arguments, including the calls
/// DRED does not trace. Slow: diagnostic only.
void SetCloseProbeEnabled(bool enabled);
/// boot.cfg "present_queue=1": devices created from now on present on a direct queue of their
/// own, so a frame's copy to the back buffer runs as soon as its rendering is done instead of
/// after whatever the emulation submitted behind it.
void SetPresentQueue(bool enabled);
bool CloseProbeEnabled();
/// Runs run(scratch) on the scratch lists, on the recording worker after the real call. Kept
/// until the command's window closes: a failing window is run again call by call, to name the
/// first one that makes Close fail.
void ProbeAppend(ID3D12GraphicsCommandList* list,
                 std::function<void(ID3D12GraphicsCommandList*)> run, const char* call,
                 std::string arguments);
/// The real list is about to close: closes the scratch lists.
void ProbeBeforeClose();
/// Logs how the real list's Close went next to the scratch lists'.
void ProbeReportClose(bool real_failed);
/// The state the real list has when a probed call runs, set again on a scratch list when it
/// starts: root arguments are only checked against a bound root signature, tables against
/// bound heaps.
void ProbeTrackHeaps(UINT count, ID3D12DescriptorHeap* const* heaps);
void ProbeTrackRootSignature(bool compute, ID3D12RootSignature* signature);
void ProbeTrackPipeline(ID3D12PipelineState* pipeline);
/// Pairs the real list's BeginQuery/EndQuery and logs a query begun twice, ended without a
/// begin, or still open when the list closes.
void ProbeTrackQuery(bool begin, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index);
/// The real list was reset: it starts with no state again.
void ProbeResetState();

/// The app's memory in use and its limit, false when unknown. On the Xbox the GPU allocates from
/// the same 5 GiB budget as the rest of the process, which DXGI does not show.
using AppMemoryQuery = bool (*)(u64& used, u64& limit);
/// Set by the frontend before the renderer is created; makes the caches' memory usage count the
/// whole app (see Device::CacheMemoryUsage).
void SetAppMemoryQuery(AppMemoryQuery query);
/// The app's memory in use and its limit through the frontend's query; false when none is set or
/// it fails.
bool QueryAppMemory(u64& used, u64& limit);
/// The GPU's local memory in use and its budget at the caches' last pressure query (DXGI);
/// false before the first one.
bool LastGpuMemory(u64& used, u64& budget);

class Device {
public:
    Device();
    ~Device();

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    ID3D12Device* Get() const {
        return device.Get();
    }
    ID3D12CommandQueue* Queue() const {
        return queue.Get();
    }
    /// Serializes work on the queue across threads: every ExecuteCommandLists with the Signal
    /// that follows it, and IDXGISwapChain::Present, which submits to the queue internally
    /// (Present and ExecuteCommandLists called from two threads at once can deadlock).
    std::mutex& QueueMutex() const {
        return queue_mutex;
    }
    /// The queue the swapchain presents on: a queue of its own with SetPresentQueue, else Queue().
    ID3D12CommandQueue* PresentQueue() const {
        return present_queue ? present_queue.Get() : queue.Get();
    }
    /// QueueMutex for PresentQueue().
    std::mutex& PresentQueueMutex() const {
        return present_queue ? present_queue_mutex : queue_mutex;
    }
    /// PresentQueue() is not Queue(): work on it is not ordered after the emulation's by
    /// submission and has to wait for its fence.
    [[nodiscard]] bool HasPresentQueue() const noexcept {
        return present_queue != nullptr;
    }
    IDXGIFactory4* Factory() const {
        return factory.Get();
    }
    const std::string& AdapterName() const {
        return adapter_name;
    }
    /// Null when the runtime lacks ID3D12Device2 (pipeline state streams).
    ID3D12Device2* Get2() const {
        return device2.Get();
    }
    /// The depth bounds test (pipeline stream DEPTH_STENCIL1 plus OMSetDepthBounds).
    /// Any tier of conservative rasterization: the console's own answer, asked once per pipeline.
    [[nodiscard]] bool SupportsConservativeRaster() const;

    [[nodiscard]] bool SupportsDepthBounds() const {
        return depth_bounds;
    }
    /// Block-compressed textures whose top level is not whole blocks (OPTIONS8).
    [[nodiscard]] bool SupportsUnalignedBlockTextures() const {
        return unaligned_block_textures;
    }

    /// Local (device) memory budget and usage; zeroes if the adapter cannot report them.
    [[nodiscard]] DXGI_QUERY_VIDEO_MEMORY_INFO QueryVideoMemory() const;

    /// Budget exposed to the generic caches. Xbox GPU allocations share the UWP process limit, so
    /// leave room for guest DRAM, JIT code, staging and transient allocations instead of treating
    /// DXGI's whole local-memory budget as cache space.
    [[nodiscard]] u64 CacheMemoryBudget() const;

    /// Memory usage for the texture and buffer caches' garbage collection, against the budget
    /// they read at startup. With an app memory query it is that budget minus what the app has
    /// left, so the caches start evicting as the process nears its limit whoever allocates (the
    /// Series ran out at 4.8 of 5 GiB with DXGI still reporting room, 0.2.56). Otherwise the GPU
    /// usage DXGI reports.
    [[nodiscard]] u64 CacheMemoryUsage() const;
    [[nodiscard]] u64 CacheMemoryUsage(const CacheMemorySnapshot& snapshot) const;
    [[nodiscard]] CacheMemorySnapshot QueryCacheMemoryPressure() const;

    /// Signals the queue and returns the value that marks this point.
    u64 Signal();
    /// Blocks until the queue has passed value.
    void Wait(u64 value);
    /// Blocks until all submitted work is done.
    void WaitIdle();

    /// With the debug layer on (renderer_debug), moves its stored errors and warnings to the log.
    /// Called once per frame; cheap when the layer is off.
    void LogDebugMessages();
    /// Every debug layer error so far, by ID: with a hang, the first suspects.
    void LogDebugErrorSummary() const;

    /// Logs what is known about a device removal, once: the removal reason, the debug layer's
    /// pending messages and, with renderer_debug, DRED's breadcrumbs and page fault.
    void ReportDeviceRemoved();

private:
    void LogCapabilities() const;
    /// The GPU budget and usage the caches collect against, as of the last 100 ms refresh; does not
    /// enter the kernel. A discrete card's local budget is widened into system memory (see
    /// ReadCacheVideoMemory); a unified one's is DXGI's as is.
    [[nodiscard]] DXGI_QUERY_VIDEO_MEMORY_INFO QueryCacheVideoMemory() const;
    [[nodiscard]] DXGI_QUERY_VIDEO_MEMORY_INFO ReadCacheVideoMemory() const;
    void PublishCacheVideoMemory(const DXGI_QUERY_VIDEO_MEMORY_INFO& info);

    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIAdapter3> adapter3; ///< same adapter; null if it lacks IDXGIAdapter3
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Device2> device2;
    bool depth_bounds{};
    bool unaligned_block_textures{};
    ComPtr<ID3D12InfoQueue> info_queue; ///< debug layer only
    u32 debug_messages_logged{};
    /// Debug layer messages seen per ID: one repeated message must not use up the limit.
    std::unordered_map<u32, u64> debug_message_counts;
    /// The first text of each error ID, repeated next to a device removal (ReportDeviceRemoved).
    std::unordered_map<u32, std::string> debug_errors;
    u64 null_rtv_format_reports{};
    std::atomic_flag removal_reported;
    ComPtr<ID3D12CommandQueue> queue;
    mutable std::mutex queue_mutex;
    ComPtr<ID3D12CommandQueue> present_queue; ///< null unless SetPresentQueue
    mutable std::mutex present_queue_mutex;
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event{};
    u64 next_fence_value{1};
    std::string adapter_name;
    u64 initial_budget{}; ///< local video memory budget when the device was created
    bool discrete_memory{}; ///< not UMA: textures past the local budget can live in system memory
    std::atomic<u64> cache_video_used{};
    std::atomic<u64> cache_video_budget{};
    std::jthread video_memory_thread; ///< last member: stops before the rest goes away
};

} // namespace D3D12
