// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "video_core/control/channel_state_cache.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_d3d12/d3d12_blit_image.h"
#include "video_core/renderer_d3d12/d3d12_buffer_cache.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_fence_manager.h"
#include "video_core/renderer_d3d12/d3d12_indirect_buffer.h"
#include "video_core/renderer_d3d12/d3d12_local_memory_scratch.h"
#include "video_core/renderer_d3d12/d3d12_pipeline_cache.h"
#include "video_core/renderer_d3d12/d3d12_conditional_rendering.h"
#include "video_core/renderer_d3d12/d3d12_query_cache.h"
#include "video_core/renderer_d3d12/d3d12_stream_output.h"
#include "video_core/renderer_d3d12/d3d12_vertex_realign.h"
#include "video_core/renderer_d3d12/d3d12_tess_emulation.h"
#include "video_core/renderer_d3d12/d3d12_texture_cache.h"
#include "video_core/renderer_d3d12/diagnostics/d3d12_draw_hunt.h"
#include "video_core/renderer_d3d12/diagnostics/d3d12_glitch_hunt.h"
#include "video_core/renderer_d3d12/diagnostics/d3d12_material_trace.h"
#include "video_core/diagnostics/full_capture.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/semaphore_order.h"

namespace Tegra {
struct FramebufferConfig;
}

namespace D3D12 {

void SetMaterialGpuProbeEnabled(bool enabled);
/// Draws recorded before the command list is submitted (512 by default), for A/B tests.
void SetSubmitDraws(u32 draws);

class AccelerateDMA final : public Tegra::Engines::AccelerateDMAInterface {
public:
    AccelerateDMA(BufferCache& buffer_cache, TextureCache& texture_cache, DrawHunt& draw_hunt);
    bool BufferCopy(GPUVAddr src, GPUVAddr dst, u64 amount) override;
    bool BufferClear(GPUVAddr address, u64 amount, u32 value) override;
    bool ImageToBuffer(const Tegra::DMA::ImageCopy&, const Tegra::DMA::ImageOperand&,
                       const Tegra::DMA::BufferOperand&) override;
    bool BufferToImage(const Tegra::DMA::ImageCopy&, const Tegra::DMA::BufferOperand&,
                       const Tegra::DMA::ImageOperand&) override;

private:
    template <bool IS_UPLOAD>
    bool BufferImageCopy(const Tegra::DMA::ImageCopy&, const Tegra::DMA::BufferOperand&,
                         const Tegra::DMA::ImageOperand&);
    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    DrawHunt& draw_hunt; ///< constructed after this; only used once the rasterizer runs
};

/// Hang A/B ("stencil_split=0"): two-sided stencil draws once, with the front state.
void SetStencilFaceSplits(bool enabled);
[[nodiscard]] bool StencilFaceSplitsEnabled() noexcept;

class RasterizerD3D12 final : public VideoCore::RasterizerInterface,
                              protected VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
public:
    RasterizerD3D12(Tegra::GPU& gpu, Tegra::MaxwellDeviceMemoryManager& device_memory,
                    const Device& device, Scheduler& scheduler, const ShaderCompiler& compiler,
                    BufferCacheRuntime& buffer_runtime, TextureCacheRuntime& texture_runtime,
                    DescriptorRing& descriptor_ring, SamplerHeap& sampler_heap,
                    BlitImageHelper& blit_helper, StagingBufferPool& staging);
    ~RasterizerD3D12() override;

    void Draw(bool, u32) override;
    void DrawIndirect() override;
    void DrawTexture() override;
    void Clear(u32) override;
    void DispatchCompute() override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override;
    bool HasDrawTransformFeedback() override;
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override;
    void DisableGraphicsUniformBuffer(size_t, u32) override;
    void FlushAll() override;
    // Memory materialization only, NOT a complete GPU checkpoint. The coordinator must already
    // have parked CPU/services and drained guest command producers, and call on the GPU thread.
    bool MaterializeCheckpointMemory() override;
    void FlushCheckpointRegion(DAddr address, u64 size) override;
    void FlushRegion(DAddr, u64, VideoCommon::CacheType = VideoCommon::CacheType::All) override;
    bool MustFlushRegion(DAddr, u64,
                         VideoCommon::CacheType = VideoCommon::CacheType::All) override;
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr, u64) override;
    void InvalidateRegion(DAddr, u64,
                          VideoCommon::CacheType = VideoCommon::CacheType::All) override;
    void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void OnCacheInvalidation(PAddr, u64) override;
    bool OnCPUWrite(PAddr, u64) override;
    /// GPU thread, before a cache is used: applies the guest writes cpu_write_defer queued.
    void DrainCpuWrites();
    void InvalidateGPUCache() override;
    void UnmapMemory(DAddr, u64) override;
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override;
    void SignalFence(std::function<void()>&&) override;
    void SyncOperation(std::function<void()>&&) override;
    void SignalSyncPoint(u32) override;
    void SignalReference() override;
    void ReleaseFences(bool = true) override;
    void FlushAndInvalidateRegion(DAddr, u64,
                                  VideoCommon::CacheType = VideoCommon::CacheType::All) override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;
    /// Submits between draws once the list being recorded holds many uploads.
    void FlushIfUploadHeavy();
    void TickFrame() override;

    /// The bottleneck hunt; the renderer ends its frames.
    [[nodiscard]] DrawHunt& BottleneckHunt() noexcept {
        return draw_hunt;
    }
    /// After each presented frame: the glitch hunt, its per-frame log line and the runtime
    /// diagnostic toggles the in-game menu may have switched.
    void DiagnosticsFrameEnd(double interval_ms);
    bool AccelerateConditionalRendering() override;
    bool AccelerateSurfaceCopy(const Tegra::Engines::Fermi2D::Surface&,
                               const Tegra::Engines::Fermi2D::Surface&,
                               const Tegra::Engines::Fermi2D::Config&) override;
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override;
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override;
    void LoadDiskResources(u64, std::stop_token,
                           const VideoCore::DiskResourceLoadCallback&) override;
    void InitializeChannel(Tegra::Control::ChannelState&) override;
    void BindChannel(Tegra::Control::ChannelState&) override;
    void ReleaseChannel(s32) override;

    /// A guest image the display can sample directly (see RendererD3D12::Composite).
    struct DisplayTexture {
        D3D12_CPU_DESCRIPTOR_HANDLE srv;
        u32 width;
        u32 height;
    };

    /// The texture cache image holding the framebuffer at framebuffer_addr, transitioned for
    /// sampling, or nullopt when the guest wrote it from the CPU (as RasterizerVulkan).
    std::optional<DisplayTexture> AccelerateDisplay(const Tegra::FramebufferConfig& config,
                                                    DAddr framebuffer_addr);

    /// Logs every draw, clear and skipped draw until turned off: one frame of it, taken on two
    /// machines, shows where their output starts to differ.
    /// With dump_targets, each framebuffer is also written next to the log (trace\*.bmp) when
    /// the draws move to another one, and rt0's NaN/Inf count is logged after every draw (slow:
    /// every draw waits for the GPU).
    void SetDrawTrace(bool enabled, bool dump_targets = false);
    /// Explicit bounded capture with target snapshots and an optional native pixel probe.
    /// Refuses an intensive trace; the caller ends it after the selected present intervals.
    bool BeginMaterialTrace(u64 pixel_shader = 0, s32 probe_x = -1, s32 probe_y = -1,
                            std::array<u64, 2> snapshot_shaders = {},
                            std::array<u32, 2> snapshot_vertices = {});
    void EndMaterialTrace(bool intervals_complete = true);
    /// Copies the exact composited image handed to presentation, with capture/frame identity.
    void CaptureMaterialPresent(ID3D12Resource* resource, u64 frame);
    void PollMaterialReadbacks();
    void RunFullCaptureSelfTest();

private:
    using FullCaptureViews = std::vector<PipelineBindings::CapturedImageView>;
    void CaptureFullBuffers(std::span<const TracedBuffer> buffers, bool after);
    void CaptureFullImages(const FullCaptureViews& views, const Framebuffer* framebuffer, bool after);
    void CaptureFullImage(Image& image, u32 subresource, std::string_view role, bool after,
                          ID3D12Resource* actual = nullptr);
    void CaptureFullImageRange(Image& image, std::span<const u32> subresources,
                               std::string_view role, bool after, ID3D12Resource* actual);
    struct FullCaptureImageSnapshot {
        ComPtr<ID3D12Resource> resource; // Pin identity until End; pointer reuse cannot hit the cache.
        u64 operation;
        u32 binding;
        u32 subresources;
    };
    std::unordered_map<std::string, FullCaptureImageSnapshot> full_capture_images;
    void CaptureFullPipeline(const GraphicsPipeline& pipeline, const PipelineBindings& bindings);
    u64 full_capture_operation{};
    StagingBufferRef full_capture_staging{};
    StagingBufferRef& FullCaptureStaging();
    /// What the glitch hunt records of a draw; filled along DrawRun, written when it returns.
    struct GlitchNote {
        bool active{};
        bool configured{}; ///< the buffer cache holds this draw's bindings
        u8 kind{};         ///< 0 draw, 1 indexed, 2 indirect, 3 indexed indirect, 4 vertex texture split
        Hunt::Outcome outcome{Hunt::Outcome::Skipped};
        const void* pipeline{};
        u64 vs{};
        u64 ps{};
        const void* framebuffer{};
        u32 lost_slots{};
        bool emulated{};
        bool rewritten{};
        bool has_params{};
        u32 count{};
        u32 instances{};
        u32 first{};
        u32 base_vertex{};
        u32 base_instance{};
    };
    void GlitchDraw(const GlitchNote& note);
    /// The views a captured draw sampled and their descriptors, for its S lines.
    std::vector<VideoCommon::ImageViewId> glitch_views;
    std::vector<std::string> glitch_filters;
    void GlitchTextures(u32 frame, u32 call);
    /// Transform feedback of a recorded draw: buffer registers, host bindings, what the pass
    /// left in each buffer and, for D3D12 stream output, the filled-size counters after it.
    void GlitchTransformFeedback(u32 frame, u32 call, const GraphicsPipeline& pipeline);
    /// Glitch hunt v21: a transform feedback (skinning) pass's attribute formats, whole vertex
    /// streams and uniform buffers up to the shader's size, guest and host, to replay it offline.
    void GlitchSkinDump(u32 frame, u32 call);
    bool GlitchReadsGpuVertices();
    /// The bindings of the draw or dispatch the buffer cache configured last.
    void GlitchBindings(u32 frame, u32 call, const GlitchNote* draw, bool compute);
    /// Glitch hunt v12: a dispatch's storage buffers to the capture's .bin, host and guest
    /// before it, the written ones' host bytes after it.
    void GlitchComputeDump(u32 frame, u32 call, bool after);
    struct DrawParams {
        u32 num_vertices;
        u32 num_instances;
        u32 first_index;
        u32 base_vertex;
        u32 base_instance;
        bool is_indexed;
        u32 runtime_first_vertex; ///< what gl_VertexIndex adds to SV_VertexID
    };
    /// Root arguments of a vertex shader writing transform feedback (TransformFeedbackStorage).
    void SetTransformFeedbackArguments(CommandStream* cmd, const PipelineLayout& layout,
                                       const DrawParams& params);
    void CapturePickProbes(const GraphicsPipeline& pipeline, const PipelineBindings& bindings,
                           std::span<const TracedBuffer> geometry,
                           const Framebuffer& framebuffer, const DrawParams& params,
                           Maxwell::PrimitiveTopology topology);
    /// Full capture: replays one configured draw with replacement pixel shaders
    /// (exe dir shader_probes/) into a float32 target and records a window of it.
    void CaptureShaderProbes(const GraphicsPipeline& pipeline, const PipelineBindings& bindings,
                             std::span<const TracedBuffer> geometry,
                             const Framebuffer& framebuffer, const DrawParams& params,
                             Maxwell::PrimitiveTopology topology);
    /// Whether CaptureShaderProbes will replay this draw (counts it: at most two per capture).
    bool TakeShaderProbe(const GraphicsPipeline& pipeline, const DrawParams& params);
    /// Set for a probed draw: its large texture arrays are read back again before it, so the
    /// probes and the copy see the same moment.
    bool full_capture_fresh_arrays{};
    bool full_capture_probe_taken{};
    struct ViewportState {
        u32 yz_flip_mask;
        float width;
        float height;
    };

    using IndirectParams = Tegra::Engines::Maxwell3D::DrawManager::IndirectParams;

    /// Whether the guest culls both faces of the draw's polygons, which draws nothing.
    bool CullsEveryPrimitive() const;

    // The implementation is split by concern: d3d12_rasterizer.cpp (draws, dispatches, memory
    // and sync), d3d12_rasterizer_state.cpp (command-list state), d3d12_rasterizer_indirect.cpp,
    // d3d12_rasterizer_clear.cpp and diagnostics/d3d12_draw_trace.cpp (SetDrawTrace).

    /// Records changed state and then the draw. Command-list state is invalidated on every reset.
    /// Draw, with the texture handle of pipelines that take it per primitive once it is known.
    void DrawRun(bool is_indexed, u32 instance_count, std::optional<u32> vertex_texture_handle);
    /// Splits a draw of such a pipeline into runs of primitives with one handle, in guest order,
    /// reading the handles from the vertex buffer.
    void DrawVertexTextureRuns(const GraphicsPipeline& pipeline, bool is_indexed,
                               u32 instance_count);
    void RecordDraw(GraphicsPipeline& pipeline, const PipelineBindings& bindings,
                    const Framebuffer& framebuffer, const DrawParams& params,
                    Maxwell::PrimitiveTopology topology, bool pending = false);
    /// Whether a draw whose pipeline is still building can be recorded ahead of it (pso_defer): it
    /// takes nothing from the PSO but the PSO, and no diagnostic looks at it.
    [[nodiscard]] bool CanDeferDraw(const GraphicsPipeline& pipeline) const;
    /// Records a bound draw. D3D12 has one stencil reference and one pair of masks, so when the
    /// guest gives each face its own, the faces are drawn apart, each with a pipeline that culls
    /// the other.
    template <typename Draw>
    void DrawStencilFaces(GraphicsPipeline& pipeline, Maxwell::PrimitiveTopology topology,
                          Draw&& draw) {
        const auto& regs = maxwell3d->regs;
        if (!StencilFaceSplitsEnabled() || regs.stencil_enable == 0 ||
            regs.stencil_two_side_enable == 0 ||
            (regs.stencil_front_ref == regs.stencil_back_ref &&
             static_cast<u8>(regs.stencil_front_func_mask) ==
                 static_cast<u8>(regs.stencil_back_func_mask) &&
             static_cast<u8>(regs.stencil_front_mask) == static_cast<u8>(regs.stencil_back_mask))) {
            draw();
            return;
        }
        if (BeginStencilFaces(pipeline, topology)) {
            draw();
            NextStencilFace(pipeline);
        }
        draw();
    }
    /// Prepares the first draw of DrawStencilFaces; false if that draw is the only one.
    [[nodiscard]] bool BeginStencilFaces(GraphicsPipeline& pipeline,
                                         Maxwell::PrimitiveTopology topology);
    void NextStencilFace(GraphicsPipeline& pipeline);
    /// The pipeline drawing only back faces, with the guest's back-face stencil masks.
    [[nodiscard]] ID3D12PipelineState* BackFaces(GraphicsPipeline& pipeline);
    /// RecordDraw without the draw (ExecuteIndirect replaces it).
    void BindDrawState(const GraphicsPipeline& pipeline, const PipelineBindings& bindings,
                       const Framebuffer& framebuffer, const DrawParams& params,
                       Maxwell::PrimitiveTopology topology,
                       std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> compatible_targets = {},
                       bool pending = false);
    /// With dred=1, traces the guest constant buffers of a draw whose vertex shader dump_shader
    /// names.
    void TraceWatchedVertexShader(u64 vertex_shader);
    void InvalidateCommandListState();
    void InvalidateGraphicsState();
    /// Sets the root constants, tables, integer sampler CBV and local memory pool of a draw that
    /// differ from the ones the command list holds for the bound root signature.
    void SetGraphicsRootArguments(CommandStream* cmd, const GraphicsPipeline& pipeline,
                                  const PipelineBindings& bindings, const DrawParams& params);
    /// The stage constants of a draw (the tess levels, or the line width and viewport size),
    /// with the mirrored border masks.
    [[nodiscard]] std::array<f32, STAGE_CONSTANT_WORDS> StageConstants(
        const GraphicsPipeline& pipeline, const PipelineBindings& bindings) const;
    /// A draw of a pipeline that emulates tessellation (TessEmulation), on the state
    /// BindDrawState bound.
    /// Capture slots of an instance of the current indexed draw: its largest index plus one.
    [[nodiscard]] u32 TessIndexSlots() const;
    /// boot.cfg hang_draw: whether this draw is the one a hang report named.
    [[nodiscard]] bool IsHangDraw(const GraphicsPipeline& pipeline, const DrawParams& params) const;
    /// Logs the guest positions the hang draw reads: count, non-finite and huge values, bounds.
    void DumpHangDraw(const DrawParams& params);
    u32 hang_draw_dumps{};
    void RecordTessellatedDraw(GraphicsPipeline& pipeline, const PipelineBindings& bindings,
                               const DrawParams& params);
    /// The guest root arguments of the draw, as compute ones, for its control shader.
    void SetTessControlRootArguments(CommandStream* cmd, const GraphicsPipeline& pipeline,
                                     const PipelineBindings& bindings);
    void ApplyPendingStateInvalidation();
    /// A configured draw whose pipeline is still building: whether it waited for it (true, the
    /// pipeline is ready) or is skipped (async_pipelines). UINT32_MAX vertices when unknown.
    [[nodiscard]] bool WaitPendingPipeline(GraphicsPipeline* pipeline, u32 vertices, u32 instances,
                                           bool indexed);
    /// Indirect draws of topologies rewritten on the CPU: reads the arguments and draws directly.
    void DrawIndirectOnCpu(const IndirectParams& params);
    [[nodiscard]] ViewportState ComputeViewports(
        std::array<D3D12_VIEWPORT, Maxwell::NumViewports>& viewports) const;
    ViewportState UpdateViewports(CommandStream* cmd);
    void UpdateScissors(CommandStream* cmd);
    [[nodiscard]] D3D12_RECT ScissorRect(size_t index) const;
    void QueryFallback(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32);
    /// StreamingByteCount from the stream output counters (see StreamOutput).
    void QueryByteCount(GPUVAddr, VideoCommon::QueryPropertiesFlags, u32 stream);
    /// DrawAuto: a draw of as many vertices as a transform feedback byte count holds.
    void DrawByteCount(const IndirectParams& params);

    // Draw trace (diagnostics/d3d12_draw_trace.cpp).
    /// One trace line (SetDrawTrace): what was recorded or why it was skipped.
    void TraceDraw(std::string_view what, const GraphicsPipeline* pipeline,
                   const Framebuffer* framebuffer, std::span<const VideoCommon::ImageViewId> views,
                   u32 vertices, u32 instances);
    /// Writes the color targets and the depth plane of a traced framebuffer as trace\*.bmp.
    void DumpTargets(std::span<const VideoCommon::ImageId> targets);
    /// Copies level 0 / layer 0 of an image back and waits for it. Returns its NaN/Inf texel
    /// count (nullopt when the format is not decoded); with a name, also logs per-channel stats
    /// and writes trace\<name>.bmp.
    std::optional<u64> DumpTarget(const Image& image, const std::string* bmp_name,
                                  u32 subresource = 0);
    bool QueueMaterialReadback(ID3D12Resource* resource, u32 subresource,
                               DXGI_FORMAT format, const std::string& name, const D3D12_BOX* region = nullptr);
    void ProbeMaterialIntermediates(const GraphicsPipeline& pipeline, const PipelineBindings& bindings,
        const Framebuffer& framebuffer, const DrawParams& params, Maxwell::PrimitiveTopology topology);
    bool material_gpu_probe_done{};
    u64 ExportTargetReadback(StagingBufferRef& readback,
                             const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint,
                             DXGI_FORMAT format, const std::string* bmp_name, bool native);
    /// Logs the NaN/Inf texels of every level and layer of a sampled image (once per trace).
    void DumpTextureNonFinite(const Image& image);
    /// For every traced draw: reads each bound cbuf, vertex and index buffer back from the GPU and
    /// compares it with guest memory. Logs the ones that differ, or all of them (with the index
    /// range against the vertex buffer sizes) when verbose.
    void CheckTracedBuffers(std::span<const TracedBuffer> buffers, const DrawParams& params,
                            bool verbose);
    /// Decodes a sampled image again from guest memory (as the texture cache uploads it) and
    /// compares every level and layer with what the GPU holds. Logs the levels that differ.
    void CheckTracedTexture(const Image& image);
    /// Which texels of the depth target the last traced draw changed: written as
    /// trace\<index>_dz.bmp at a quarter of the size (white cells hold a changed texel), with the
    /// count and bounding box returned for the trace line.
    std::string TraceDepthChanges(const Image& depth);

    Tegra::GPU& gpu;
    Tegra::MaxwellDeviceMemoryManager& device_memory;
    const Device& device;
    Scheduler& scheduler;
    StagingBufferPool& staging;
    BufferCacheRuntime& buffer_runtime;
    TextureCacheRuntime& texture_runtime;
    DescriptorRing& descriptor_ring;
    SamplerHeap& sampler_heap;
    BlitImageHelper& blit_helper;
    IndirectArgumentRing indirect_args;
    StreamOutput stream_output;
    VertexRealigner vertex_realigner;
    TessEmulation tess_emulation;
    std::vector<u32> indirect_words; ///< CPU part of the ExecuteIndirect records
    GuestDescriptorQueue descriptor_queue;
    BufferCache buffer_cache;
    TextureCache texture_cache;
    PipelineCache pipeline_cache;
    LocalMemoryPool local_memory_pool;
    Vulkan::StateTracker state_tracker;
    struct CommandListState {
        bool valid{};
        bool heaps_bound{};
        /// CommandStream::GraphicsWrites() after the rasterizer's last own writes: a different
        /// count means another pass changed the root signature, targets, viewport or topology.
        u64 writes_seen{};
        ID3D12RootSignature* graphics_root{};
        std::array<SIZE_T, VideoCommon::NUM_RT> color_targets{};
        u32 num_color_targets{};
        SIZE_T depth_target{};
        std::array<float, 4> blend_factor{};
        std::array<float, 2> depth_bounds{0.0f, 1.0f};
        u32 stencil_ref{};
        D3D12_PRIMITIVE_TOPOLOGY topology{D3D_PRIMITIVE_TOPOLOGY_UNDEFINED};
        ViewportState viewport{};
        /// Graphics root arguments set since graphics_root was bound: a root signature change
        /// discards them, so they are cleared with it.
        struct RootArguments {
            bool valid{};
            std::array<u32, PUSH_CONSTANT_WORDS> push_constants{};
            std::array<u32, 16> runtime_words{};
            u64 resource_table{};
            u64 sampler_table{};
            std::array<D3D12_GPU_VIRTUAL_ADDRESS, PipelineLayout::MAX_ROOT_CBVS> root_cbvs{};
            D3D12_GPU_VIRTUAL_ADDRESS integer_samplers{};
            D3D12_GPU_VIRTUAL_ADDRESS texture_remap{};
            D3D12_GPU_VIRTUAL_ADDRESS local_memory_scratch{};
        } root_args;
    } command_state;
    bool channel_bound{};
    bool state_invalidation_pending{};
    // The query runtime owns the scheduler callback lifetime and clears every submission callback
    // in its destructor. Keep it after the state captured by our reset callback, so it is destroyed
    // first, and before the cache built on it, which it outlives.
    QueryCacheRuntime query_runtime;
    /// Before fence_manager: its release thread runs the semaphore writes that use it.
    VideoCore::SemaphoreOrder::Tracker semaphore_order;
    QueryCache query_cache;
    ConditionalRendering conditional_rendering;
    AccelerateDMA accelerate_dma;
    FenceManager fence_manager;
    DrawHunt draw_hunt;
    GlitchHunt glitch_hunt;
    /// RecordDraw wraps the draw in GlitchHunt probe queries (set around it while capturing).
    bool glitch_probe{};
    /// Draws whose vertex slots a mid-draw command list restart left unbound, at the last frame.
    u64 glitch_lost_vertex_draws{};
    /// Glitch hunt: the pass being recorded (consecutive draws and clears into one framebuffer).
    /// Its color targets are read back (V lines) once the guest's target registers change,
    /// before the next draw records anything, and at the end of the frame.
    struct GlitchPass {
        const Framebuffer* framebuffer{};
        SlotVector<Image>* images{};
        std::array<ImageId, NUM_RT> ids{};
        /// Held so a resource the cache frees meanwhile cannot be mistaken for a new one.
        std::array<ComPtr<ID3D12Resource>, NUM_RT> resources{};
        std::array<DXGI_FORMAT, NUM_RT> formats{};
        std::array<u32, NUM_RT> subresources{};
        u64 signature{};
        u32 first_call{};
        u32 last_call{};
        u32 draws{};
        u32 clears{};
        bool active{};
    };
    GlitchPass glitch_pass;
    /// Hash of the guest registers that choose the render targets.
    [[nodiscard]] u64 GlitchTargetSignature() const;
    /// A draw or clear recorded into framebuffer as call.
    void GlitchPassNote(const Framebuffer* framebuffer, u32 call, bool clear);
    /// Ends the pass when the target registers changed, or always when force is set.
    void GlitchPassCheck(std::string_view why, bool force = false);
    void GlitchPassEnd(std::string_view why);
    /// Cache state of an indirect draw's argument range before Configure synchronizes it.
    struct GlitchIndirect {
        bool mapped{};
        bool cpu_modified{};
        bool gpu_modified{};
    };
    [[nodiscard]] GlitchIndirect GlitchIndirectBefore(const IndirectParams& params);
    /// "A" line (guest view of the arguments) and "T" lines (the words ExecuteIndirect reads),
    /// recorded right before the draw's argument copies.
    void GlitchIndirectArgs(const IndirectParams& params, const GlitchIndirect& before,
                            Buffer* buffer, u32 offset);
    /// Guest words of the last indirect draw's arguments, for its v13 instance-range dumps.
    std::vector<u32> glitch_args_words;
    u32 glitch_args_call{~0u};
    u32 glitch_args_stride{}; ///< in words
    u32 glitch_args_count{};  ///< words per draw
    /// Glitch hunt v13: host bytes an indirect draw's vertex stage reads (the streamed uniforms
    /// and the GPU-written storage range its instances reach), to the capture's .bin.
    void GlitchDrawDump(u32 call);
    bool logged_integer_clear{};
    bool logged_indexed_transform_feedback{};
    bool logged_draw_texture{};
    bool logged_first_draw{};
    bool logged_stencil_ref{};
    bool logged_layer_clear{};
    bool logged_first_dispatch{};
    bool logged_indirect_dispatch{};
    bool logged_indirect_draw{};
    bool logged_cpu_indirect_draw{};
    bool logged_byte_count_draw{};
    /// Draws, clears and dispatches since the last FlushCommands submission.
    u32 draw_counter{};
    /// cpu_write_defer: queued writes into memory that became GPU-modified meanwhile, invalidated
    /// at the next InvalidateGPUCache as OnCPUWrite's deferred writes are.
    std::vector<std::pair<DAddr, u64>> cpu_writes_after_gpu;
    std::vector<std::pair<DAddr, u64>> cpu_writes_drained;
    /// pso_loading: VideoCore::Perf Draws at the last composite.
    u64 composite_draws{};
    LoadingDetector loading_detector;
    /// Diagnostic: what the draws between a ZPass counter reset and its report did.
    struct ZPassDiag {
        u32 attempted{}, recorded{}, conditional{}, culled{}, no_pipeline{}, rejected{},
            skipped_shader{}, empty{}, pending{};
        std::array<u64, 4> vs{}, ps{};
        std::array<u32, 4> depth_test{};
    } zpass_diag;
    // Draw trace state (diagnostics/d3d12_draw_trace.cpp).
    bool trace_draws{};
    MaterialTraceBudget material_trace;
    std::unordered_map<std::string, u32> material_trace_records;
    struct MaterialTarget {
        VideoCommon::ImageId id{};
        ComPtr<ID3D12Resource> resource;
        VideoCommon::SubresourceBase base{};
        u64 area{};
    };
    std::array<MaterialTarget, 3> material_targets; // RT0, one auxiliary color, depth.
    SlotVector<Image>* material_images{};
    u32 material_capture_id{};
    u64 material_capture_stamp{};
    void DumpMaterialTargets();
    void DumpMaterialShaderTarget(const GraphicsPipeline& pipeline, const Framebuffer& framebuffer,
                                  u32 vertices);
    void CaptureMaterialSampledInputs(const GraphicsPipeline& pipeline,
                                     std::span<const VideoCommon::ImageViewId> views, u32 vertices,
                                     const Framebuffer& framebuffer);
    MaterialSnapshotSelection material_snapshots;
    struct MaterialReadback {
        StagingBufferRef buffer;
        ComPtr<ID3D12Resource> source;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
        DXGI_FORMAT format;
        u64 tick;
        u64 bytes;
        std::string name;
        u32 rows{};
        u64 row_bytes{};
        u32 subresource{};
    };
    std::vector<MaterialReadback> material_readbacks;
    u64 material_readback_bytes{};
    static constexpr u64 MATERIAL_READBACK_LIMIT = 64ULL << 20;
    void ProbeMaterialDraw(const GraphicsPipeline& pipeline, const Framebuffer& framebuffer);
    void DumpMaterialProbe(bool complete);
    struct MaterialProbeRecord {
        u32 draw, target, format, x, y, width, height, subresource;
        u64 address, vertex_shader, pixel_shader;
    };
    static constexpr u32 MATERIAL_PROBE_LIMIT = 2048;
    static constexpr u32 MATERIAL_PROBE_SLOT_BYTES = 32 * 256;
    std::vector<MaterialProbeRecord> material_probe_records;
    StagingBufferRef material_probe_buffer{};
    struct PendingMaterialProbe {
        StagingBufferRef buffer;
        std::vector<MaterialProbeRecord> records;
        u64 tick;
        std::string name;
        u32 omitted;
    };
    std::optional<PendingMaterialProbe> pending_material_probe;
    void ExportMaterialProbe(PendingMaterialProbe& probe);
    struct MaterialBufferReadback {
        StagingBufferRef buffer;
        ComPtr<ID3D12Resource> source;
        std::vector<u8> streamed;
        u64 tick;
        u32 size;
        std::string name;
    };
    std::vector<MaterialBufferReadback> material_buffer_readbacks;
    std::unordered_set<std::string> material_input_pairs;
    u64 material_input_bytes{};
    std::unordered_set<std::string> material_sampled_depth;
    u64 material_sampled_depth_bytes{};
    void CaptureMaterialInputs(const GraphicsPipeline& pipeline,
                               std::span<const TracedBuffer> buffers, const DrawParams& params);
    /// Menu capture: the stream output buffers and counters after a draw that captures transform
    /// feedback natively, with its declaration and the guest's layout. Bounded per capture.
    void CaptureMaterialStreamOutput(const GraphicsPipeline& pipeline, const DrawParams& params);
    u32 material_xfb_draws{};
    u64 material_xfb_bytes{};
    s32 material_probe_x{-1}, material_probe_y{-1};
    u32 material_probe_omitted{};
    void LogDrawTrace(std::string_view line);
    bool trace_dumps{};
    u32 trace_index{};
    /// Color targets then depth of the framebuffer the traced draws go to (ids, not the
    /// Framebuffer: the cache may delete it before the draws move on).
    std::array<VideoCommon::ImageId, VideoCommon::NUM_RT + 1> traced_targets{};
    SlotVector<Image>* traced_images{};
    std::unordered_set<GPUVAddr> traced_textures;
    /// Last rt0 NaN/Inf count per target, and whether the last traced draw raised it.
    std::unordered_map<GPUVAddr, u64> traced_non_finite;
    bool trace_non_finite_grew{};
    u32 traced_buffers_checked{};
    u32 traced_buffers_differing{};
    /// Last contents of each traced depth target (plane 0, rows packed), for TraceDepthChanges.
    std::unordered_map<GPUVAddr, std::vector<u8>> traced_depth;
    u32 traced_textures_checked{};
    u32 traced_textures_differing{};
};

} // namespace D3D12
