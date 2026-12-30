// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_d3d12/d3d12_blit_image.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_buffer_cache.h"
#include "video_core/renderer_d3d12/d3d12_device.h"
#include "video_core/renderer_d3d12/d3d12_menu_image.h"
#include "video_core/renderer_d3d12/d3d12_present_fsr.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/d3d12_shader_compiler.h"
#include "video_core/renderer_d3d12/d3d12_staging_buffer_pool.h"
#include "video_core/renderer_d3d12/d3d12_swapchain.h"
#include "video_core/renderer_d3d12/d3d12_texture_cache.h"
#include "video_core/renderer_d3d12/d3d12_rasterizer.h"
#include "video_core/renderer_d3d12/d3d12_present_manager.h"

namespace D3D12 {

/// Presented frame whose draws go to the log (the draw trace), and how many presented frames the
/// trace spans from it (a game may present more than once per frame it draws). Frame 0 keeps the
/// default: the frame that ends in frame_1.bmp. Set before boot (boot.cfg "trace_frame=",
/// "trace_frames=").
void SetTracedFrame(u32 frame, u32 count = 1);

/// Traces the draws of the next `count` presented frames (and writes their render targets), even
/// in a session played by hand. Any thread.
void TraceNextFrames(u32 count);
/// Bounded metadata across two present intervals, optional PS filter. Safe from the UI thread.
void TraceNextMaterialFrame(u64 pixel_shader = 0);
void SetMaterialProbe(s32 x, s32 y);
void SetMaterialSnapshotShaders(u64 first, u64 second);
void SetMaterialSnapshotVertexCounts(u32 first, u32 second);

/// Whether presents write frame*.bmp and trace a frame's draws (the default). Off for a session
/// played by hand (boot.cfg "play=1"). Set before boot.
void SetFrameDiagnostics(bool enabled);

/// Shows the progress of the disk shader cache build on screen, if renderer is the D3D12 one
/// (see RendererD3D12::ShowLoadProgress). A LoadDiskResources callback for the frontend.
void ShowLoadProgress(VideoCore::RendererBase& renderer, size_t done, size_t total);


/// Direct3D 12 renderer: a device and swapchain on the UWP CoreWindow, presenting the guest's
/// display framebuffer. The framebuffer is deswizzled on the CPU and drawn to the window with
/// Eden's own blit shaders, translated SPIR-V -> DXIL at runtime (phase 2). If that shader path is
/// unavailable, the phase-1 CPU scale + copy is used instead. Guest GPU work is routed through the
/// D3D12 rasterizer and its phase-3 caches, queries, DMA and fence manager.
///
/// Presentation already runs on the rasterizer infrastructure (phase 3a): the scheduler's command
/// list and ticks, staging memory from the stream buffer, and descriptors from the shader-visible
/// ring and the sampler heap.
///
/// Frames are composited into the present manager's frames, which copies them to the swapchain
/// and presents them on its own thread (d3d12_present_manager.h).
///
/// Implementation files: renderer_d3d12.cpp (setup, Composite, Present), d3d12_present_blit.cpp
/// (GPU path; its FSR 1 passes in d3d12_present_fsr.cpp), d3d12_present_cpu.cpp (CPU fallback),
/// d3d12_overlay.cpp, and in diagnostics/
/// d3d12_perf_report.cpp and d3d12_frame_dump.cpp.
class RendererD3D12 final : public VideoCore::RendererBase {
public:
    explicit RendererD3D12(Core::Frontend::EmuWindow& emu_window,
                           Tegra::MaxwellDeviceMemoryManager& device_memory, Tegra::GPU& gpu,
                           std::unique_ptr<Core::Frontend::GraphicsContext> context);
    ~RendererD3D12() override;
    /// Explicit diagnostic gate only, never called by normal gameplay.
    void RemoveDeviceForProbe();

    [[nodiscard]] bool IsDeviceLost() const;

    void Composite(std::span<const Tegra::FramebufferConfig> framebuffers) override;

    std::vector<u8> GetAppletCaptureBuffer() override;

    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }

    [[nodiscard]] std::string GetDeviceVendor() const override {
        return device.AdapterName();
    }

    /// Presents a progress bar and "done/total" on a black screen while the disk shader cache
    /// builds its pipelines. For the boot thread, before the guest runs (nothing else presents
    /// then); updates at most every 33 ms.
    void ShowLoadProgress(size_t done, size_t total, std::string_view phase = {});

    /// Shows (or with nullopt removes) the frontend menu and presents the last guest frame with
    /// it. GPU thread only.
    void ShowGameMenu(std::optional<MenuImage> menu);
    /// Shows (or removes) the notice over the game from the next present on. GPU thread only.
    void ShowGameNotice(std::optional<MenuImage> notice);
    /// Queues the motion view for the next present. Any thread.
    void PostMotionView(std::optional<MenuImage> view);
    [[nodiscard]] std::pair<u32, u32> ScreenSize() const {
        return {swapchain.Width(), swapchain.Height()};
    }
    /// Presents at another size from now on. False keeps the current one. GPU thread only, while
    /// the guest is paused.
    [[nodiscard]] bool ResizeOutput(u32 width, u32 height);
    /// The last guest frame composited again without the HUD or the menu and read back, never
    /// presented. Empty when it is not a GPU image. GPU thread only, while the guest is paused.
    [[nodiscard]] MenuImage CaptureFrame();

    /// Stops the boot screen's thread (SetBootScreen) and drops its image, leaving its last
    /// frame on screen.
    void EndBootScreen();

private:
    /// Presents the boot screen from a thread of its own until EndBootScreen.
    void StartBootScreen(BootScreen draw);
    /// Copies the frontend menu and notice into frame (in RENDER_TARGET state, as it leaves it).
    void DrawGameMenu(CommandStream* cmd, PresentFrame& frame);
    /// An image the frontend draws over the game, kept on the GPU: uploaded when it changes, only
    /// copied (or blended) on every present after that.
    struct OverlayImage {
        std::optional<MenuImage> image;
        ComPtr<ID3D12Resource> texture;
        u32 texture_width{};
        u32 texture_height{};
        bool dirty{};
        /// Drawn with premultiplied alpha over the frame instead of copied: the texture then
        /// rests as a shader resource, read through srv.
        bool blended{};
        D3D12_CPU_DESCRIPTOR_HANDLE srv{};
    };
    void SetOverlay(OverlayImage& overlay, std::optional<MenuImage> image);
    /// Uploads a changed image into the overlay's texture. False when there is nothing to show.
    bool UploadOverlay(CommandStream* cmd, OverlayImage& overlay);
    void CopyOverlay(CommandStream* cmd, PresentFrame& frame, OverlayImage& overlay);
    /// Blends a blended overlay over frame through the premultiplied present pipeline; copies it
    /// when that pipeline is missing (the CPU present path).
    void BlendOverlay(CommandStream* cmd, PresentFrame& frame, OverlayImage& overlay);
    /// Takes the motion view posted since the last present, if any. GPU thread.
    void TakeMotionView();
    [[nodiscard]] bool HasOverlay() const {
        return game_menu.image.has_value() || game_notice.image.has_value();
    }
    /// While pipelines build (VideoCore::ShaderNotify), a small panel in the bottom-right corner
    /// of back buffer rtv (in RENDER_TARGET state): three dots that cycle and the shader count.
    void DrawShaderIndicator(CommandStream* cmd, D3D12_CPU_DESCRIPTOR_HANDLE rtv);
    /// Cached performance panel; CPU/queue at 2 Hz, resident process RAM at most 1 Hz.
    void DrawPerformanceOverlay(CommandStream* cmd,
                                D3D12_CPU_DESCRIPTOR_HANDLE rtv);
    void DrawTraceIndicator(CommandStream* cmd, D3D12_CPU_DESCRIPTOR_HANDLE rtv);
    /// Builds the blit root signature and PSO from translated SPIR-V; false (logged) on failure.
    bool CreateBlitPipeline();
    /// (Re)creates the guest texture and its SRV for a new size.
    void PrepareGuestImage(u32 width, u32 height);

    /// Deswizzles the guest layer into `linear`; false if there is nothing to show.
    bool ReadGuestLayer(const Tegra::FramebufferConfig& framebuffer);
    /// Converts the cropped, flipped guest image to RGBA8 at its own size (shader path).
    void CopyGuestImage(const Tegra::FramebufferConfig& framebuffer, u8* dst, u32 row_pitch);
    /// Converts and letterboxes the guest image into the window-sized upload image (CPU path).
    void ScaleGuestImage(const Tegra::FramebufferConfig& framebuffer, u8* dst, u32 row_pitch);

    /// Records the shader-path upload of the CPU-read guest image into guest_texture.
    void RecordUpload(const StagingBufferRef& upload);

    /// One layer of the guest composition: its offline SRV, its size, the normalized region the
    /// screen shows (as Tegra::NormalizeCrop: the screen's top edge samples crop.top) and how it
    /// blends over the layers below it.
    struct CompositeLayer {
        D3D12_CPU_DESCRIPTOR_HANDLE srv;
        u32 width;
        u32 height;
        Common::Rectangle<f32> crop;
        Tegra::BlendMode blending{};
    };
    /// Draws the layers into frame, letterboxed and back to front (the last one on top): with FSR 1
    /// when it is selected, enlarges the image and there is a single layer, with the bilinear blit
    /// otherwise; then the overlays. Allocates the frame's descriptors before recording anything of
    /// it, since allocating from a full ring flushes.
    void RecordComposite(PresentFrame& frame, std::span<const CompositeLayer> layers);
    /// The FSR passes for the single layer on the current screen, or nullopt for the bilinear blit
    /// (also when an applet shares the screen with the game: FSR takes one source).
    std::optional<Fsr::Plan> PlanFsr(const CompositeLayer& layer, bool single_layer);
    /// Transitions and clears frame, binds it and sets the letterboxed screen viewport.
    void BeginComposite(CommandStream* cmd, PresentFrame& frame);
    /// The bilinear blit of one layer's descriptor into the bound frame, with its blend mode.
    void RecordBlit(CommandStream* cmd, const CompositeLayer& layer,
                    D3D12_GPU_DESCRIPTOR_HANDLE source_table,
                    D3D12_GPU_DESCRIPTOR_HANDLE sampler_table);
    /// Composites the guest images the GPU rendered (texture cache) into frame, back to front,
    /// without reading them back. False when any layer is not a cached image: the frame then falls
    /// back to the CPU path of the bottom layer, as before.
    bool CompositeLayers(std::span<const Tegra::FramebufferConfig> framebuffers, PresentFrame& frame);
    /// Records the CPU-path copy of the upload image into frame.
    void RecordCopy(const StagingBufferRef& upload, PresentFrame& frame);
    /// Submits the recorded frame and hands it to the present manager.
    void Present(FrameLease&& frame, const PresentInfo& info = {});
    void CaptureGuestPresent(FrameLease& frame, bool new_frame);
    /// Records a copy of frame into readback memory (before Present).
    StagingBufferRef RecordFrameReadback(PresentFrame& frame);
    /// Waits for the copy and writes it as frame.bmp next to the log: the one way to see what
    /// the console presented without a capture card.
    void WriteFrameDump(StagingBufferRef& readback, u32 dump_index);

    Tegra::MaxwellDeviceMemoryManager& device_memory;
    Tegra::GPU& gpu;
    Device device;
    Swapchain swapchain;
    ShaderCompiler shader_compiler;
    Scheduler scheduler;
    StagingBufferPool staging_pool;
    TransferBufferPool transfer_buffers; ///< GPU scratch buffers of both caches' copies
    BufferCacheRuntime buffer_cache_runtime;
    CpuDescriptorAllocator view_descriptors;    ///< offline CBV/SRV/UAV
    CpuDescriptorAllocator sampler_descriptors; ///< offline samplers
    CpuDescriptorAllocator rtv_descriptors;
    CpuDescriptorAllocator dsv_descriptors;
    TextureCacheRuntime texture_cache_runtime;
    DescriptorRing descriptor_ring;
    SamplerHeap sampler_heap;
    BlitImageHelper blit_helper;
    PresentFsr present_fsr;
    RasterizerD3D12 rasterizer;
    /// After everything it uses: its present thread stops before they go away.
    PresentManager present_manager;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; ///< window-sized image (CPU path)
    u64 upload_size{};

    // Shader path
    bool blit_ready{};
    ComPtr<ID3D12RootSignature> blit_root_signature;
    /// One present blit pipeline per Tegra::BlendMode (Opaque, Premultiplied, Coverage): the blit
    /// is recorded once per guest layer, bottom layer first.
    std::array<ComPtr<ID3D12PipelineState>, 3> blit_pipelines;
    D3D12_CPU_DESCRIPTOR_HANDLE linear_sampler{};
    ComPtr<ID3D12Resource> guest_texture;
    D3D12_CPU_DESCRIPTOR_HANDLE guest_srv{};
    u32 guest_width{};
    u32 guest_height{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT guest_footprint{};
    u64 guest_upload_size{};

    std::vector<u8> linear; ///< deswizzled guest framebuffer
    int crop_left{};
    int crop_top{};
    int crop_width{};
    int crop_height{};
    bool present_failed{};
    /// The frontend menu while open, and the layer stack last composited, to redraw it paused.
    /// More than one layer means an applet (the Mii editor, the software keyboard) over the game.
    OverlayImage game_menu;
    /// A notice over the running game (a chat message), drawn over the menu.
    OverlayImage game_notice;
    /// The controller the emulated gyro moves, under the menu. Not counted by HasOverlay: frame
    /// generation stays on while it shows, the game keeps playing under it.
    OverlayImage game_motion{.blended = true};
    std::mutex motion_mutex;
    /// Posted by the frontend's thread, taken at the next present: unset when nothing new.
    std::optional<std::optional<MenuImage>> pending_motion;
    /// While CaptureFrame composites: the guest's image only, nothing drawn over it.
    bool bare_composite{};
    /// The last composite went through FSR: frame generation stays off while FSR upscales.
    bool last_composite_fsr{};
    std::vector<Tegra::FramebufferConfig> last_framebuffers;
    /// How many layers the last composited frame had, to log a change only once.
    size_t logged_layer_count{};
    /// What the present last logged about FSR, so it logs again only when that changes.
    struct FsrLogState {
        bool active{};
        u32 source_width{};
        u32 source_height{};
        u32 output_width{};
        u32 output_height{};
        f32 sharpness{};
        bool operator==(const FsrLogState&) const = default;
    };
    std::optional<FsrLogState> fsr_logged;
    bool logged_accelerated{};
    u32 accelerated_frames{};
    u32 material_trace_presents_remaining{};
    u32 material_trace_repeats{}; ///< Repeated composites seen during the active capture
    u64 material_guest_presents{};
    bool logged_fallback{};
    u32 indicator_frames{}; ///< frames the shader indicator has been drawn, for its animation
    std::chrono::steady_clock::time_point last_load_present{};
    struct PerformanceOverlay {
        std::chrono::steady_clock::time_point sample_time{};
        std::chrono::steady_clock::time_point memory_sample_time{};
        std::string memory_line;
        u64 cpu_ticks{};
        u64 gpu_us{};
        u32 frames{};
        bool cpu_valid{};
        double last_frame_ms{};
        double max_frame_ms{};
        std::vector<D3D12_RECT> text;
        std::vector<D3D12_RECT> warning_text; ///< The frontend's amber lines.
        D3D12_RECT panel{};
        u64 trace_key{};
        LONG trace_top{};
        std::vector<D3D12_RECT> trace_text;
        D3D12_RECT trace_panel{};
    } performance_overlay;

    /// Frame pacing statistics, logged every PACING_WINDOW frames: the interval between
    /// Composite calls and the time the GPU thread spends blocked on frame pacing and Present.
    struct PacingStats {
        static constexpr u32 WINDOW = 300;
        std::chrono::steady_clock::time_point last_composite{};
        std::array<double, WINDOW> intervals_ms{};
        u32 frames{};
        u32 hitches{}; ///< intervals over 1.5 vblanks
        double total_ms{};
        double max_interval_ms{};
        double max_wait_ms{};
        double max_present_ms{};
    } pacing;
    void RecordPacing(double wait_ms, double present_ms);
    /// Where a slow frame (or a pacing window) spent its time, from VideoCore::Perf.
    void ReportPerf(double interval_ms);
    void ReportPerfWindow(u32 frames, double total_ms);
    VideoCore::Perf::Snapshot perf_frame{};  ///< counters at the previous present
    VideoCore::Perf::Snapshot perf_window{}; ///< counters at the start of the pacing window

    /// What a hitch spent its time on. The first ones up to GameCpu are timed per frame and
    /// compared with their usual share; PageFaults and Render are what is left when none stands out.
    enum class HitchCause : u8 {
        Pipelines, JitCompile, FileReads, CacheGc, NewResources, TextureDecode, GuestReadback,
        Gpu, GameCpu, PageFaults, Render,
        // GameCpu told apart by what held the game: memory coming back from the swap file, a
        // wait for the GPU or a free framebuffer, one long system call or service request.
        GameSwap, GameGpuWait, GameService, Count,
    };
    static constexpr size_t NUM_TIMED_HITCH_CAUSES = static_cast<size_t>(HitchCause::GameCpu) + 1;
    /// Always-on hitch detection (d3d12_perf_report.cpp): each presented interval is compared with
    /// the recent normal one, and a slow frame is logged with its likely cause. Per frame it costs
    /// the counter reads the perf report already did, a few loads and one process memory query.
    struct HitchProbe {
        struct HostTotals {
            u64 jit_compiles{};
            u64 jit_compile_ns{};
            u64 jit_invalidations{};
            u64 file_reads{};
            u64 file_read_bytes{};
            u64 file_read_us{};
            u64 page_faults{};
            // What the game's side did (Common::HostStalls, Common::Permafrost).
            u64 time_ns{};
            u64 tsc{};
            std::array<u64, 4> core_idle_us{};
            std::array<u64, 4> core_cycles{};
            u64 swap_stall_us{};
            u64 swap_ins{};
            u64 swap_read_bytes{};
            u64 guest_call_us{};
            u64 guest_requests{};
            u64 guest_request_us{};
        };
        HostTotals host{};                ///< totals at the previous present
        double normal_ms{};               ///< moving average of the presented interval
        std::array<double, NUM_TIMED_HITCH_CAUSES> usual_ms{}; ///< moving average of each cause
        double usual_swap_ms{};       ///< moving average of the game's waits for swapped memory
        double usual_guest_wait_ms{}; ///< and for the GPU and free framebuffers
        std::chrono::steady_clock::time_point log_second{};
        u32 logged_this_second{};
        // Over the pacing window.
        std::array<u32, static_cast<size_t>(HitchCause::Count)> window_causes{};
        u32 window_hitches{};
        u32 window_unlogged{};
        double window_worst_ms{};
        HitchCause window_worst{};
        // The latest one, for the performance overlay.
        double last_ms{};
        HitchCause last_cause{};
        std::chrono::steady_clock::time_point last_time{};
    } hitch;
    [[nodiscard]] HitchProbe::HostTotals ReadHostTotals() const;
    [[nodiscard]] static HitchProbe::HostTotals HostDelta(const HitchProbe::HostTotals& now,
                                                          const HitchProbe::HostTotals& before);
    void ReportHitchWindow(u32 frames);
    /// Last: it presents with everything above.
    std::jthread boot_screen;
};

} // namespace D3D12
