// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <eden_spirv_to_dxil.h>

#include "shader_recompiler/shader_info.h"
#include "video_core/renderer_d3d12/d3d12_cache_policy.h"
#include "video_core/renderer_d3d12/d3d12_bc_copy.h"
#include "video_core/renderer_d3d12/d3d12_border_color.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_gc_readback.h"
#include "video_core/renderer_d3d12/d3d12_reinterpreted_copies.h"
#include "video_core/renderer_d3d12/d3d12_resource_allocator.h"
#include "video_core/renderer_d3d12/d3d12_transfer_buffer_pool.h"
#include "video_core/renderer_d3d12/d3d12_staging_buffer_pool.h"
#include "video_core/texture_cache/accelerated_swizzle.h"
#include "video_core/texture_cache/image_view_base.h"
#include "video_core/texture_cache/texture_cache_base.h"
#include "video_core/texture_cache/util.h"

namespace D3D12 {

using Common::SlotVector;
using VideoCommon::ImageId;
using VideoCommon::NUM_RT;
using VideoCommon::Region2D;

class BarrierBatch;
class BlitImageHelper;
class Device;
class Scheduler;
class Image;
class ImageView;
class Framebuffer;
class Sampler;

/// A depth buffer bound read-only while shaders sample it: D3D12 cannot read a resource in
/// DEPTH_WRITE (the reads return garbage, zeros on the PC), so both uses share this state.
constexpr D3D12_RESOURCE_STATES DEPTH_SAMPLED_STATE =
    D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

struct FormatInfo {
    DXGI_FORMAT resource;
    DXGI_FORMAT view;
    DXGI_FORMAT srv;
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT stencil_srv = DXGI_FORMAT_UNKNOWN;
    /// The CPU decodes the guest data first (ASTC): staging holds copy_format blocks, not guest ones.
    bool converted{};
    /// No DXGI equivalent yet: the image exists (so the cache keeps working) but is not transferred.
    bool supported = true;
    /// Pixel format whose block layout the staging data uses (the guest format unless converted).
    VideoCore::Surface::PixelFormat copy_format = VideoCore::Surface::PixelFormat::Invalid;
};

/// DXGI formats of a guest pixel format (the texture cache's table; texel buffers use it too).
[[nodiscard]] FormatInfo SurfaceFormat(VideoCore::Surface::PixelFormat format);

class TextureCacheRuntime {
    friend Image;
    friend ImageView;
    friend Framebuffer;
    friend Sampler;

public:
    TextureCacheRuntime(const Device& device, Scheduler& scheduler, StagingBufferPool& staging,
                        TransferBufferPool& transfer_buffers, CpuDescriptorAllocator& views,
                        CpuDescriptorAllocator& samplers, CpuDescriptorAllocator& rtvs,
                        CpuDescriptorAllocator& dsvs);
    ~TextureCacheRuntime();

    void Finish();
    // D3D12 requires equal physical MRT view extents. Pitch-backed guest targets
    // can have different padding widths even though their logical render area agrees.
    std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> PrepareCompatibleDrawTargets(
        const Framebuffer& framebuffer, u32 bound_mask);
    void FinishCompatibleDrawTargets(const Framebuffer& framebuffer);

    /// Where shader blits go (set by the renderer once the helper exists; null means skip).
    void SetBlitHelper(BlitImageHelper* helper) noexcept { blit_helper = helper; }
    StagingBufferRef UploadStagingBuffer(size_t size, bool deferred = false);
    /// Copy footprint layout uploads are unswizzled into, so they need no repack.
    VideoCommon::HostRowLayout UploadRowLayout() const noexcept {
        return {D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT};
    }
    StagingBufferRef DownloadStagingBuffer(size_t size, bool deferred = false);
    void ReleaseCheckpointStaging() {
        TrimCheckpointTransfers(0);
        staging.ReleaseRetiredDownloads();
    }
    /// Frees the transfer buffers a capture's image copies went through once they pool more than
    /// `keep` bytes; below that they are reused by the next image, which saves recreating them.
    void TrimCheckpointTransfers(u64 keep = u64{16} << 20);
    [[nodiscard]] u64 TransferPoolBytes() const { return transfer_buffers.PooledBytes(); }
    void FreeDeferredStagingBuffer(StagingBufferRef& ref);
    [[nodiscard]] bool CanCheckpointImage(
        const Image& image, std::span<const VideoCommon::BufferImageCopy> copies) const;
    [[nodiscard]] std::vector<u8> ReadCheckpointImage(
        Image& image, std::span<const VideoCommon::BufferImageCopy> copies);
    /// Maintenance readback: false keeps the image until its copy fence completes. CPU-demand
    /// downloads retain their synchronous path. The returned map is pinned until CompleteGcDownload.
    bool PrepareGcDownload(Image& image, std::span<const VideoCommon::BufferImageCopy> copies,
                           StagingBufferRef& map);
    void CompleteGcDownload(Image& image);
    void ReleaseGcReadback(StagingBufferRef& map);
    void TickFrame();
    [[nodiscard]] CacheMemorySnapshot BeginMemoryGuardFrame() {
        pressure_snapshot = device.QueryCacheMemoryPressure();
        pressure_level = cache_pressure.Update(pressure_snapshot);
        pressure_sampled = true;
        return pressure_snapshot;
    }
    u64 GetDeviceLocalMemory() const;
    u64 GetDeviceMemoryUsage() const;
    std::optional<VideoCommon::TextureGcPolicy> GetTextureGcPolicy(bool second_pass);
    /// Over the texture cap: the image lives in a heap mostly free, so evicting it helps empty one.
    [[nodiscard]] bool InSparseHeap(const Image& image) const;
    [[nodiscard]] bool HasSparseHeaps() const noexcept { return has_sparse_heaps; }
    /// Bytes of live images one frame may move out of sparse heaps (SetHeapCompaction).
    [[nodiscard]] u64 HeapCompactionBudget() const noexcept;
    /// Moves the image out of its sparse heap into free space of a fuller one. The caller drops
    /// the image's views: their descriptors name the old resource.
    bool RelocateImage(Image& image);
    /// The glitch page's array A/B (SetArrayOwnMemory, SetArrayRewrite) on one image, each
    /// frame while either is on. True when the image moved: the caller drops its views.
    bool ArrayExperiment(Image& image);
    [[nodiscard]] bool ArrayExperimentsOn() const noexcept;
    [[nodiscard]] u64 DepthFeedbackCopies() const noexcept { return depth_feedback_copies; }
    bool CanReportMemoryUsage() const { return true; }
    std::optional<size_t> GetSamplerHeapBudget() const { return SamplerHeap::CAPACITY; }

    void CopyImage(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);
    void CopyImageMSAA(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);
    /// CopyImage between resource formats of different DXGI families: through a buffer.
    void CopyThroughBuffer(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);
    /// A color image's texels (R16 as D16, R32F as D32F) drawn into a depth image as its depth,
    /// one full-screen triangle per layer. False when the shader path cannot take them.
    bool CopyColorIntoDepth(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);
    /// CopyImage of plain texels holding blocks (a GPU-encoded texture) into a block-compressed
    /// array the CPU decodes (Image::IsBcDecoded): the GPU decodes them. False if it cannot.
    bool CopyBlocksIntoDecoded(Image& dst, Image& src,
                               std::span<const VideoCommon::ImageCopy> copies);
    /// Exact BC blocks -> integer texels, using the preserved guest representation.
    bool CopyDecodedBlocks(Image& dst, Image& src,
                           std::span<const VideoCommon::ImageCopy> copies);
    /// Color <-> depth copies whose texels mean the same on both sides (R16_UNORM <-> D16_UNORM,
    /// R32_FLOAT <-> D32_FLOAT): the bits are copied (ReinterpretImage) instead of converted by
    /// a shader (ConvertImage).
    bool ShouldReinterpret(Image& dst, Image& src) const noexcept;
    void ReinterpretImage(Image& dst, Image& src,
                          std::span<const VideoCommon::ImageCopy> copies);
    void ConvertImage(Framebuffer*, ImageView&, ImageView&);
    /// Returns whether it drew the whole destination region; false when it drew nothing or,
    /// for depth-stencil targets, only depth.
    bool BlitImage(Framebuffer*, ImageView&, ImageView&, const Region2D&, const Region2D&,
                   Tegra::Engines::Fermi2D::Filter, Tegra::Engines::Fermi2D::Operation);
    /// True when every path BlitImage may take between these images, seen through views of these
    /// formats, either rewrites the destination region whole or draws nothing at all. The texture
    /// cache then skips uploading a destination the blit covers, and puts the upload back when
    /// BlitImage reports it drew nothing.
    bool BlitCanReplaceDestination(const Image& dst, const Image& src,
                                   VideoCore::Surface::PixelFormat dst_format,
                                   VideoCore::Surface::PixelFormat src_format) const noexcept;

    bool CanAccelerateImageUpload(Image& image) const noexcept;
    bool CanUploadMSAA() const noexcept { return false; }
    /// Images flagged AcceleratedUpload: map holds the guest's swizzled blocks, which a compute
    /// shader decodes (ASTC) or unswizzles (Image::IsGpuUnswizzled).
    void AccelerateImageUpload(Image& image, const StagingBufferRef& map,
                               std::span<const VideoCommon::SwizzleParameters> swizzles, u32, u32);
    /// Reads back the finished ASTC array layer probes (ProbeAstcArrayLayers) and reports the
    /// shapes with misread layers to VideoCommon::ReportAstcArrayMisread. Each frame.
    void PollAstcArrayProbes();
    void InsertUploadMemoryBarrier() {}
    /// Clears are recorded immediately; nothing is deferred.
    void FlushDeferredClear() {}
    bool CanDownloadMsaa(const VideoCommon::ImageInfo&) const noexcept { return false; }
    void TransitionImageLayout(Image& image);
    bool HasBrokenTextureViewFormats() const noexcept { return false; }
    bool HasNativeBgr() const noexcept { return true; }
    bool HasNativeASTC() const noexcept { return false; }
    void BarrierFeedbackLoop() {}

    /// Copy scratch the submission being recorded still holds (TransferBufferPool).
    [[nodiscard]] u64 PendingTransferBytes() const {
        return transfer_buffers.PendingReleaseBytes();
    }

    [[nodiscard]] FormatInfo Format(VideoCore::Surface::PixelFormat format) const;
    /// Whether a typed view format supports all the given capabilities on this device.
    [[nodiscard]] bool SupportsView(DXGI_FORMAT format, D3D12_FORMAT_SUPPORT1 support1,
                                    D3D12_FORMAT_SUPPORT2 support2 = D3D12_FORMAT_SUPPORT2_NONE) const;

    /// RTV (attachment < NUM_RT) or DSV (attachment == NUM_RT) of `count` layers from `first`,
    /// counted from the attachment view's base, for a clear that names layers. Free it with
    /// FreeLayerTarget once recorded. Null when the attachment cannot be viewed by layer.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE LayerTarget(const Framebuffer& framebuffer,
                                                          size_t attachment, u32 first,
                                                          u32 count);
    void FreeLayerTarget(D3D12_CPU_DESCRIPTOR_HANDLE handle, bool depth);

    /// RTV of no resource, bound in the render target slots a framebuffer leaves empty.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE NullRenderTarget(bool multisample = false) const noexcept {
        return multisample ? null_rtv_ms : null_rtv;
    }

private:
    /// Clears a 1x1 D24 image to 0.5 and reads its depth plane back to set depth24_readback_float.
    void ProbeDepth24Readback();
    void EnsureAstcRgbaScratch(u32 width, u32 height);
    /// One band of a GPU ASTC upload, as VerifyGpuAstcBand compares it.
    struct AstcVerifyBand {
        const Image& image;
        const StagingBufferRef& map;
        const VideoCommon::SwizzleParameters& swizzle;
        const VideoCommon::Accelerated::BlockLinearSwizzle2DParams& params;
        u32 mip_width;
        u32 rows;
        u32 block_width;
        u32 block_height;
        u32 bc3_row_pitch;
        u64 bc3_bytes;
    };
    /// SetAstcGpuVerify (diagnostics/d3d12_astc_verify.cpp): reads the band's GPU BC3 and RGBA
    /// back, waits, and logs how they differ from the CPU decoder's.
    void VerifyGpuAstcBand(const AstcVerifyBand& band);
    /// SetStencilBlitVerify (diagnostics/d3d12_stencil_blit_verify.cpp): after a recorded
    /// depth-stencil blit, reads the stencil plane of both subresources back, waits, and logs the
    /// texels that differ from the expected copy.
    void VerifyStencilBlit(Image& dst_image, u32 dst_subresource, Image& src_image,
                           u32 src_subresource, const Region2D& dst_region,
                           const Region2D& src_region);
    void EnsureAstcBcScratch(u64 size);
    /// Before the first upload of an ASTC array recompressed to BC (Auto mode): writes a marker
    /// block into each layer and level with the copy engine, reads them through the texture unit
    /// and keeps the result for PollAstcArrayProbes. The upload then overwrites the markers.
    void ProbeAstcArrayLayers(Image& image);
    struct AstcArrayProbe {
        u64 tick;
        ComPtr<ID3D12Resource> markers;  ///< upload heap, one block per 512 bytes
        ComPtr<ID3D12Resource> results;  ///< UAV the shader writes
        ComPtr<ID3D12Resource> readback; ///< results copied for the CPU
        VideoCommon::ImageInfo info;
        GPUVAddr gpu_addr;
        u8 kind; ///< 0 BC1, 1 BC3, 2 BC4
        u32 salt;
        u32 width;
        u32 height;
        u32 layers;
        u32 levels;
    };
    std::vector<AstcArrayProbe> astc_array_probes;
    u32 astc_array_probe_count{};
    /// AccelerateImageUpload of a block-linear color image: each band of each level and layer is
    /// unswizzled into a scratch footprint and copied into the image.
    void UnswizzleImageUpload(Image& image, const StagingBufferRef& map,
                              std::span<const VideoCommon::SwizzleParameters> swizzles);
    /// AccelerateImageUpload of an Image::IsGpuBcDecoded image (d3d12_bcn_gpu_decoder.cpp).
    void BcnImageUpload(Image& image, const StagingBufferRef& map,
                        std::span<const VideoCommon::SwizzleParameters> swizzles);
    /// A blit whose source and destination are the same image (a mip chain built level by level,
    /// a copy between layers or regions): the source region goes through a scratch texture.
    void BlitWithinImage(ImageView& dst, ImageView& src, const Region2D& dst_region,
                         const Region2D& src_region, Tegra::Engines::Fermi2D::Filter filter);
    /// A blit with a multisampled source or target. Regions are in pixels of the images.
    bool BlitMultisample(ImageView& dst, ImageView& src, const Region2D& dst_region,
                         const Region2D& src_region, Tegra::Engines::Fermi2D::Filter filter);
    void EnsureSelfBlitScratch(DXGI_FORMAT format, u32 width, u32 height);
    void TransitionSelfBlitScratch(D3D12_RESOURCE_STATES next);
    /// Buffer index (0 or 1) of Image::CopyDepthStencilFrom, at least size bytes, in COMMON. Copies
    /// on the queue run in order, so each region copy reuses it after a barrier back to COMMON
    /// instead of taking new buffers while the GPU still reads the last frame's.
    [[nodiscard]] ID3D12Resource* DepthCopyScratch(u32 index, u64 size);

    const Device& device;
    Scheduler& scheduler;
    StagingBufferPool& staging;
    CpuDescriptorAllocator& view_descriptors;
    CpuDescriptorAllocator& sampler_descriptors;
    CpuDescriptorAllocator& rtv_descriptors;
    CpuDescriptorAllocator& dsv_descriptors;
    TextureResourceAllocator texture_allocator;
    TransferBufferPool& transfer_buffers; ///< shared with the buffer cache; trimmed here
    CachePressureController cache_pressure;
    CachePressure pressure_level{};
    CacheMemorySnapshot pressure_snapshot{};
    bool pressure_sampled{};
    bool over_texture_cap{}; ///< texture heaps above texture_cap, sampled each frame
    u64 texture_cap{}; ///< this frame's cap: texture_memory_cap grown into the headroom
    std::vector<bool> sparse_heaps; ///< by heap index, refreshed each GC frame over the cap
    bool has_sparse_heaps{};
    u64 gc_pending_bytes{};
    u64 gc_peak_pending_bytes{};
    u64 gc_queued{}, gc_ready{}, gc_stale{}, gc_sync{};
    D3D12_CPU_DESCRIPTOR_HANDLE null_rtv{};
    D3D12_CPU_DESCRIPTOR_HANDLE null_rtv_ms{};
    BlitImageHelper* blit_helper{};
    /// Reused by single-layer ASTC uploads. Bands cap the live decode/encode workspace at 40 MiB.
    ComPtr<ID3D12Resource> astc_rgba_scratch;
    ComPtr<ID3D12Resource> astc_bc_scratch;
    D3D12_RESOURCE_STATES astc_rgba_state{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES astc_bc_state{D3D12_RESOURCE_STATE_COMMON};
    u32 astc_rgba_width{};
    u32 astc_rgba_height{};
    u64 astc_bc_size{};
    /// Source copy for BlitWithinImage, kept for the next blit of the same family.
    ComPtr<ID3D12Resource> self_blit_scratch;
    D3D12_RESOURCE_STATES self_blit_state{D3D12_RESOURCE_STATE_COMMON};
    DXGI_FORMAT self_blit_format{DXGI_FORMAT_UNKNOWN};
    u32 self_blit_width{};
    u32 self_blit_height{};
    std::array<ComPtr<ID3D12Resource>, 2> depth_copy_scratch;
    std::array<u64, 2> depth_copy_scratch_size{};
    /// MIN/MAX sampler reductions need tiled resources tier 2; the Xbox Series reports tier 1 and
    /// creating such a sampler there removes the device (DXGI_ERROR_INVALID_CALL).
    bool supports_min_max_filter{};
    /// The Xbox Series keeps D24 depth as 32-bit float and copies those bits to buffers unchanged,
    /// while a buffer -> texture copy reads 24-bit UNORM: depth footprints read back from a D24
    /// image are then converted to UNORM before they go anywhere (ProbeDepth24Readback).
    bool depth24_readback_float{};
    u64 depth_feedback_copies{};
    struct MrtScratch {
        std::unique_ptr<Image> image;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    };
    std::array<MrtScratch, NUM_RT> mrt_scratch;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, NUM_RT> mrt_targets{};
    u32 mrt_active{};
    u64 mrt_normalizations{};
    /// Format pairs ConvertImage skipped, each logged once (a game asks ~20 times a frame).
    std::unordered_set<u32> unconverted_pairs;
    /// FORMAT_SUPPORT answers by format, each logged once (see SupportsView).
    mutable std::mutex format_support_mutex;
    mutable std::unordered_map<DXGI_FORMAT, D3D12_FEATURE_DATA_FORMAT_SUPPORT> format_support;
};

class Image : public VideoCommon::ImageBase {
    friend TextureCacheRuntime;
public:
    Image(TextureCacheRuntime& runtime, const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr,
          VAddr cpu_addr, bool native_blocks = false);
    explicit Image(const VideoCommon::NullImageParams& params);
    /// The resource outlives the Image until the GPU is done with it.
    ~Image();

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    Image(Image&&) noexcept;
    Image& operator=(Image&& other) noexcept;

    /// Hands its GPU memory back once the work recorded so far is done. The texture cache keeps
    /// deleted images for a few frames before destroying them; their memory does not wait.
    void ReleaseResources();

    /// Preserve the lossless guest representation before the generic cache decodes BC arrays.
    /// Native blocks are used only for transfers, never sampled (Xbox BC array workaround).
    void PreserveGuestBlocks(std::span<const u8> data,
                             std::span<const VideoCommon::BufferImageCopy> copies);
    [[nodiscard]] Image* GuestBlocks() const noexcept {
        return guest_blocks && !guest_blocks_upload_pending && !ReinterpretedAhead() &&
                       guest_blocks_version == write_version
                   ? guest_blocks.get() : nullptr;
    }

    void UploadMemory(ID3D12Resource* buffer, size_t offset,
                      std::span<const VideoCommon::BufferImageCopy> copies);
    void UploadMemory(const StagingBufferRef& map,
                      std::span<const VideoCommon::BufferImageCopy> copies);
    void DownloadMemory(ID3D12Resource* buffer, size_t offset,
                        std::span<const VideoCommon::BufferImageCopy> copies);
    void DownloadMemory(std::span<ID3D12Resource*> buffers, std::span<size_t> offsets,
                        std::span<const VideoCommon::BufferImageCopy> copies);
    void DownloadMemory(const StagingBufferRef& map,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    [[nodiscard]] ID3D12Resource* Handle() const noexcept { return resource.Get(); }
    [[nodiscard]] u64 DiagnosticWriteVersion() const noexcept { return write_version; }
    [[nodiscard]] DXGI_FORMAT ResourceFormat() const noexcept { return format.resource; }
    [[nodiscard]] DXGI_FORMAT ViewFormat() const noexcept { return format.view; }
    /// Format of plane 0's copy footprints (the resource format, typeless included).
    [[nodiscard]] DXGI_FORMAT FootprintFormat() const noexcept { return footprint_format; }
    /// How the guest data is laid out for transfers (converted formats: what the CPU decodes to).
    [[nodiscard]] const FormatInfo& TransferFormat() const noexcept { return format; }
    /// Guest levels the resource leaves out at its top (SetAstcDropTopLevel): guest level l is
    /// resource level l - LevelBias(), and the levels above it are neither uploaded nor copied.
    [[nodiscard]] u32 LevelBias() const noexcept { return level_bias; }
    /// A block-compressed image decoded on upload (arrays or unaligned base extent): its resource
    /// holds plain texels, so it does not copy to or from block-compressed images.
    [[nodiscard]] bool IsBcDecoded() const noexcept {
        return format.converted && !VideoCore::Surface::IsPixelFormatASTC(info.format);
    }
    /// In a CPU-writable heap: its first upload is written in place (SetCpuTextureWrites).
    [[nodiscard]] bool CpuWritable() const noexcept {
        return cpu_writable;
    }
    /// The texture heap the resource is placed in; SIZE_MAX for a committed resource.
    [[nodiscard]] size_t HeapIndex() const noexcept;
    /// Copies the resource on the GPU into free space of a heap in use that `avoid` does not
    /// mark (by heap index) and keeps the copy; the old one goes once the GPU is done with it.
    /// False when nothing fits. Views made before the move still name the old resource.
    bool Relocate(const std::vector<bool>& avoid);
    /// Diagnostic: copies a placed resource into a committed one of its own (false when it
    /// already is one). Views made before the move still name the old resource.
    bool MoveToOwnMemory();
    /// Diagnostic: copies the resource into a scratch resource and back, in place.
    void RewriteThroughCopy();
    /// ProbeAstcArrayLayers ran (or was not wanted) for this image.
    bool layers_probed{};
    u64 rewritten_version{~u64{}};
    u32 rewritten_generation{};
    /// An ASTC image the compute shader decodes into RGBA8 (see AccelerateImageUpload).
    [[nodiscard]] bool IsGpuDecoded() const noexcept {
        return gpu_decoded;
    }
    /// A BC image kept as plain texels (IsBcDecoded) that a compute shader decodes on upload
    /// (SetBcGpuDecode).
    [[nodiscard]] bool IsGpuBcDecoded() const noexcept {
        return gpu_bc_decoded;
    }
    /// A big block-linear color image a compute shader unswizzles on upload (SetGpuUnswizzle).
    [[nodiscard]] bool IsGpuUnswizzled() const noexcept {
        return gpu_unswizzled;
    }
    /// async_pipelines: whether a draw was recorded to it as a target. Until then, a draw to it
    /// gives it its first content and waits for its pipeline.
    [[nodiscard]] bool TargetDrawn() const noexcept {
        return target_drawn;
    }
    void MarkTargetDrawn() const noexcept {
        target_drawn = true;
    }
    /// Whether a texture copy between the two resources moves meaningful data: not when one
    /// holds data the host converted (decoded BCn arrays, ASTC) and the other a different block
    /// layout.
    [[nodiscard]] static bool AreCopyCompatible(const Image& a, const Image& b) noexcept;
    /// A depth format with a stencil plane (D24S8, D32S8): D3D12 keeps depth and stencil in two
    /// planes, which the guest packs into one texel.
    [[nodiscard]] bool IsDepthStencilPlanar() const noexcept {
        return format.stencil_srv != DXGI_FORMAT_UNKNOWN;
    }
    /// Copies both planes from src, which has the same resource format.
    void CopyDepthStencilFrom(Image& src, std::span<const VideoCommon::ImageCopy> copies);
    [[nodiscard]] u32 Subresource(s32 level, s32 layer, u32 plane = 0) const noexcept;
    /// Records the barriers into next, or adds them to batch (flushed first when the transition
    /// must record other commands).
    void Transition(D3D12_RESOURCE_STATES next, BarrierBatch* batch = nullptr);
    /// Transition for binding level as the depth target: the depth feedback snapshot of the
    /// other levels stays valid.
    void TransitionDepthTarget(s32 level, D3D12_RESOURCE_STATES next, BarrierBatch* batch);
    [[nodiscard]] D3D12_RESOURCE_STATES State() const noexcept { return state; }
    /// Readback diagnostics: barriers only, without marking image contents modified.
    std::optional<D3D12_RESOURCE_STATES> DiagnosticState(ID3D12Resource* tracked_resource) const;
    void DiagnosticTransition(ID3D12Resource* tracked_resource, D3D12_RESOURCE_STATES next);
    ID3D12Resource* DiagnosticSliceArray() const noexcept { return slice_array.Get(); }
    ID3D12Resource* DiagnosticVolume() const noexcept { return volume.Get(); }
    ID3D12Resource* DiagnosticCube() const noexcept { return cube.Get(); }
    bool IsRescaled() const noexcept { return false; }
    bool ScaleUp(bool = false) { return false; }
    bool ScaleDown(bool = false) { return false; }

    /// 2D array holding the depth slices of this 3D image, for shaders that sample it as a 2D
    /// array (Vulkan's 2D_ARRAY_COMPATIBLE views; D3D12 has no such view, and a 3D SRV where the
    /// shader declares an array reads garbage on the Series). Created on first use.
    [[nodiscard]] ID3D12Resource* SliceArray();
    /// Copies the slices again if the image was written since the last copy; call before a
    /// draw or dispatch that reads SliceArray().
    void RefreshSliceArray();

    /// One-slice 3D copy of this single-layer 2D image, for shaders that sample it as 3D (D3D12
    /// has no 3D view of a 2D resource). Null when it cannot be made. Created on first use.
    /// Images wider or taller than 2048 start at their first level that fits (VolumeLevelBias).
    [[nodiscard]] ID3D12Resource* Volume();
    /// Image level held by the volume's level 0.
    [[nodiscard]] u32 VolumeLevelBias() const noexcept { return volume_level_bias; }
    /// Copies the texels again if the image was written since the last copy; call before a
    /// draw or dispatch that reads Volume().
    void RefreshVolume();

    /// Six-face copy of this single-layer square 2D image, every face holding it, for shaders
    /// that sample it as a cube (D3D12 has no cube view of one layer). Null when it cannot be
    /// made. Created on first use.
    [[nodiscard]] ID3D12Resource* Cube();
    /// Copies the texels again if the image was written since the last copy; call before a
    /// draw or dispatch that reads Cube().
    void RefreshCube();

    /// Snapshot before a draw that samples and writes this depth/stencil attachment. Reuses the
    /// allocation; copies on the GPU without waiting. Null keeps the read-only fallback on failure.
    [[nodiscard]] Image* PrepareDepthFeedback();
    /// A copy of the image as it is now, in the storage depth feedback uses.
    [[nodiscard]] Image* TakeSnapshot();
    /// What bringing the snapshot up to date took.
    enum class SnapshotCopy : u8 { Failed, Reused, Partial, Full };
    /// A copy of a render target as a view of levels [first_level, first_level + num_levels)
    /// reads it now, read through ImageView::DepthFeedbackHandle: the shared snapshot with those
    /// levels brought up to date, or for a view of a reinterpreted copy (copy not null) a copy
    /// of that, whose format the view's SRV takes. Leaves the image in RENDER_TARGET.
    [[nodiscard]] SnapshotCopy PrepareColorSnapshot(ID3D12Resource* copy, s32 first_level,
                                                    s32 num_levels);
    /// Transition for binding level as a color target: the snapshot of the other levels stays
    /// valid.
    void TransitionColorTarget(s32 level, BarrierBatch* batch);
    /// The snapshot PrepareColorSnapshot(copy) takes; null before the first.
    [[nodiscard]] ID3D12Resource* ReinterpretedSnapshot(ID3D12Resource* copy) const noexcept;
    [[nodiscard]] Image* DepthFeedback() const noexcept { return depth_feedback.get(); }

    /// This image's texels in another typeless family of the same texel size, for views D3D12
    /// cannot cast to (the guest reads and renders an R32 image as R16G16, Game C's world
    /// map). One copy per family, through a buffer, created on first use and kept in sync
    /// (ReinterpretSync); null when it cannot be made (multisampled, refused by the device, or
    /// ReinterpretSync::MAX_COPIES families already).
    [[nodiscard]] ID3D12Resource* Reinterpreted(DXGI_FORMAT family);
    /// Families the image has copies in, for ViewCast::Request::copies.
    [[nodiscard]] std::span<const DXGI_FORMAT> ReinterpretedFamilies() const noexcept {
        return std::span{reinterpreted_families.data(), reinterpreted_sync.Count()};
    }
    /// Brings the copy up to date and makes it readable; call before a draw or dispatch that
    /// samples it.
    void ReadReinterpreted(ID3D12Resource* copy);
    /// Brings the copy up to date and makes it a render target. The copy then holds the newest
    /// texels until the image or another copy is used (that copies them back first).
    void RenderToReinterpreted(ID3D12Resource* copy);
    /// A copy holds texels the image does not have yet.
    [[nodiscard]] bool ReinterpretedAhead() const noexcept {
        return reinterpreted_sync.Ahead().has_value();
    }

    u64 allocation_tick{};

private:
    struct GcCopy {
        GcReadbackRegion rows;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
        u32 subresource;
    };
    struct GcReadback {
        TextureCacheRuntime* runtime{};
        StagingBufferRef map{};
        u64 tick{}, modification_tick{}, write_version{};
        std::vector<GcCopy> copies;
        u64 footprint_bytes{};
        bool compacted{};
        ~GcReadback();
    };
    std::unique_ptr<GcReadback> gc_readback;
    /// Shared upload implementation. mapped_at_base points at base_offset in a persistently
    /// mapped staging allocation; null asks the implementation to inspect and map the resource.
    void UploadMemoryImpl(ID3D12Resource* buffer, size_t base_offset, u8* mapped_at_base,
                          std::span<const VideoCommon::BufferImageCopy> copies);
    /// Staging layout of one BufferImageCopy (see d3d12_texture_cache.cpp).
    struct CopyLayout;
    [[nodiscard]] CopyLayout Layout(const VideoCommon::BufferImageCopy& copy) const;
    /// Writes the copies straight into the CPU-writable resource; false (nothing to rely on) when
    /// the driver refuses one, and the caller goes through staging.
    [[nodiscard]] bool WriteInPlace(const u8* mapped_at_base,
                                    std::span<const VideoCommon::BufferImageCopy> copies);
    /// Guest bytes the copies move (for the performance counters).
    [[nodiscard]] u64 TransferBytes(std::span<const VideoCommon::BufferImageCopy> copies) const;
    /// False (logged once) when this image's data cannot be transferred yet.
    [[nodiscard]] bool CanTransfer() const;
    [[nodiscard]] u64 PlanGcDownload(std::span<const VideoCommon::BufferImageCopy> copies,
                                     std::vector<GcCopy>& plan) const;
    void RecordGcDownload(const StagingBufferRef& map, std::span<const GcCopy> plan);
    /// Copies the texels between the image and its reinterpreted copy through a buffer.
    void RefreshReinterpreted(std::size_t index);
    void WriteBackReinterpreted();
    /// Index of a copy in reinterpreted_*; Count() for a resource that is none.
    [[nodiscard]] std::size_t ReinterpretedIndex(const ID3D12Resource* copy) const noexcept;
    /// Aliasing barrier, transition to the writable state and discard (see needs_placed_init).
    void InitializePlacedResource();
    /// Copies every subresource of dst from src, src_first_level levels down in src (only for
    /// single-layer sources when non-zero).
    void CopyThroughBuffer(ID3D12Resource* src, ID3D12Resource* dst, u32 src_first_level = 0);
    Image* EnsureGuestBlocks();
    bool HasGuestBlocks(const VideoCommon::ImageCopy& copy) const;
    void IncludeGuestBlocks(const VideoCommon::ImageCopy& copy);
    void TransitionReinterpreted(std::size_t index, D3D12_RESOURCE_STATES next);
    /// Hash and transparency of a CPU-decoded upload (first ones only), to compare machines.
    void LogConvertedUpload(const u8* data, const CopyLayout& layout,
                            const VideoCommon::BufferImageCopy& copy) const;

    /// Copy footprints of both planes of one depth-stencil subresource, in one buffer.
    struct PlaneFootprints {
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> planes;
        u64 size;
    };
    [[nodiscard]] PlaneFootprints Footprints(s32 level) const;
    /// Copies both planes of a whole subresource into the footprints of buffer (to_buffer) or
    /// back; the caller puts the buffer in COPY_DEST or COPY_SOURCE.
    void CopyPlanes(s32 level, s32 layer, ID3D12Resource* buffer,
                    const PlaneFootprints& footprints, bool to_buffer);
    /// The guest's packed depth-stencil texels into both planes (the split shader).
    void UploadDepthStencil(ID3D12Resource* buffer, size_t offset,
                            std::span<const VideoCommon::BufferImageCopy> copies);
    /// Both planes into packed guest texels (the merge shader).
    void DownloadDepthStencil(std::span<ID3D12Resource*> buffers, std::span<size_t> offsets,
                              std::span<const VideoCommon::BufferImageCopy> copies);

    TextureCacheRuntime* runtime{};
    ComPtr<ID3D12Resource> resource;
    std::shared_ptr<TextureResourceAllocator::Allocation> resource_allocation;
    FormatInfo format{};
    bool gpu_decoded{};
    bool gpu_bc_decoded{};
    bool gpu_unswizzled{};
    mutable bool target_drawn{};
    u32 level_bias{};
    DXGI_FORMAT footprint_format{}; ///< format GetCopyableFootprints uses for plane 0
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON};
    /// In a CPU-writable heap (SetCpuTextureWrites): its first upload may be written in place.
    bool cpu_writable{};
    /// No GPU work has used it yet: every transition clears it, and so does the first upload.
    bool untouched{true};
    /// A placed render target or depth stencil whose heap memory another resource may have used:
    /// D3D12 requires an aliasing barrier and a discard before its first use.
    bool needs_placed_init{};
    /// Bumped by every transition into a writable state: every GPU write to the image follows one.
    u64 write_version{1};
    u64 uav_work{}; ///< Scheduler::Work() that last made it a UAV
    /// The work that wrote it as a UAV and then left it in a copy state; 0 once ordered.
    u64 left_uav_in_work{};
    std::unique_ptr<Image> guest_blocks;
    BcBlockCoverage guest_blocks_coverage;
    u64 guest_blocks_version{};
    bool guest_blocks_upload_pending{};
    /// Allocates the snapshot on first use and copies the stale levels among wanted into it
    /// (the whole resource when all are stale or it is multisampled); clears their stale bits.
    /// Leaves the image in COPY_SOURCE when it copied.
    [[nodiscard]] Image* RefreshSnapshot(u64 wanted, SnapshotCopy* copy);
    /// Transition for binding level as a target: marks only that level stale, unless the
    /// transition itself rewrites the whole image.
    void TransitionTarget(s32 level, D3D12_RESOURCE_STATES next, BarrierBatch* batch);
    std::unique_ptr<Image> depth_feedback;
    bool depth_feedback_failed{};
    /// Levels written since the depth feedback snapshot, one bit each.
    u64 depth_feedback_stale{~u64{}};
    ComPtr<ID3D12Resource> slice_array;
    D3D12_RESOURCE_STATES slice_array_state{D3D12_RESOURCE_STATE_COMMON};
    u64 slice_array_version{};
    ComPtr<ID3D12Resource> volume;
    D3D12_RESOURCE_STATES volume_state{D3D12_RESOURCE_STATE_COMMON};
    u64 volume_version{};
    /// Image levels above the volume's top (3D textures stop at 2048 texels a side).
    u32 volume_level_bias{};
    /// The image has no valid 3D layout (format or size); Volume() stays null.
    bool volume_unsupported{};
    ComPtr<ID3D12Resource> cube;
    D3D12_RESOURCE_STATES cube_state{D3D12_RESOURCE_STATE_COMMON};
    u64 cube_version{};
    /// Copies in other typeless families (Reinterpreted), indexed as reinterpreted_sync's.
    using ReinterpretedArray = std::array<ComPtr<ID3D12Resource>, ReinterpretSync::MAX_COPIES>;
    ReinterpretedArray reinterpreted;
    std::array<DXGI_FORMAT, ReinterpretSync::MAX_COPIES> reinterpreted_families{};
    std::array<D3D12_RESOURCE_STATES, ReinterpretSync::MAX_COPIES> reinterpreted_states{};
    /// PrepareColorSnapshot of each copy, in its format; kept in a shader resource state
    /// between snapshots.
    ReinterpretedArray reinterpreted_snapshots;
    ReinterpretSync reinterpreted_sync;
    /// The last family the device refused a copy in: not asked for again on every view.
    DXGI_FORMAT reinterpreted_refused{DXGI_FORMAT_UNKNOWN};
};

class ImageView : public VideoCommon::ImageViewBase {
    friend Framebuffer;

public:
    ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info, ImageId image_id,
              Image& image);
    ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info, ImageId image_id,
              Image& image, SlotVector<Image>& images);
    ImageView(TextureCacheRuntime&, const VideoCommon::ImageInfo&,
              const VideoCommon::ImageViewInfo&, GPUVAddr);
    ImageView(TextureCacheRuntime&, const VideoCommon::NullImageViewParams&);
    ~ImageView();

    ImageView(const ImageView&) = delete;
    ImageView& operator=(const ImageView&) = delete;
    ImageView(ImageView&& other) noexcept;
    ImageView& operator=(ImageView&& other) noexcept;

    /// SRV declared as the shader's texture type: D3D12 requires the view dimension to match
    /// the HLSL declaration, so each type gets its own SRV, created on first use.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Handle(Shader::TextureType texture_type) const noexcept;
    /// Metadata of the prepared binding, without materializing descriptors or reading GPU data.
    [[nodiscard]] std::string DescribeSrv(Shader::TextureType texture_type,
                                        bool depth_feedback = false) const;
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE StorageView(Shader::TextureType,
                                                           Shader::ImageFormat) const noexcept {
        return uav;
    }
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE RenderTarget() const noexcept { return rtv; }
    /// The image's reinterpreted copy the RTV is on (Image::RenderToReinterpreted before
    /// drawing); null when it is on the image.
    [[nodiscard]] ID3D12Resource* RenderTargetCopy() const noexcept { return rtv_copy; }
    /// Readies the image for RenderTarget(): the copy or the image itself as a render target.
    void PrepareRender() const;
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE DepthStencil() const noexcept { return dsv; }
    /// DSV with depth (and stencil) read-only, for draws that also sample the image.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilReadOnly() const noexcept {
        return dsv_read_only;
    }
    [[nodiscard]] ID3D12Resource* ImageHandle() const noexcept { return image; }
    [[nodiscard]] GPUVAddr GpuAddr() const noexcept { return gpu_addr; }
    [[nodiscard]] u32 BufferSize() const noexcept { return buffer_size; }
    [[nodiscard]] bool IsRescaled() const noexcept;

    /// The texture cache image of this view; null for null and buffer views.
    [[nodiscard]] Image* SourceImage() const noexcept;
    struct DiagnosticView {
        ID3D12Resource* resource{};
        u32 base_mip{}, mips{}, base_layer{}, layers{}, format{}, mapping{};
        bool null_srv{};
    };
    DiagnosticView DiagnosticSrv(Shader::TextureType declared, bool feedback) const;

    /// Transitions the whole image this view belongs to (no-op for null and buffer views).
    void TransitionImage(D3D12_RESOURCE_STATES state, BarrierBatch* batch = nullptr) const;

    /// Whether its SRVs read the image's reinterpreted copy, which reading refreshes from the
    /// image (Image::ReadReinterpreted).
    [[nodiscard]] bool ReadsReinterpretedCopy() const noexcept {
        return srv_resource && srv_resource != image;
    }
    /// The image's reinterpreted copy its SRVs read; null when they read the image.
    [[nodiscard]] ID3D12Resource* ReinterpretedCopy() const noexcept {
        return ReadsReinterpretedCopy() ? srv_resource : nullptr;
    }

    /// Records what reading Handle(texture_type) needs first (a 3D image read as a 2D array
    /// refreshes its slice copy); call before the draw or dispatch, outside any other copy.
    void PrepareRead(Shader::TextureType texture_type) const;
    /// Whether PrepareRead(texture_type) has anything to do for this view.
    [[nodiscard]] bool NeedsPrepareRead(Shader::TextureType texture_type) const noexcept;
    /// PREPARE_* bits of what PrepareRead(texture_type) does: one predicate for both.
    static constexpr u8 PREPARE_REINTERPRETED = 1 << 0;
    static constexpr u8 PREPARE_SLICE_ARRAY = 1 << 1;
    static constexpr u8 PREPARE_VOLUME = 1 << 2;
    static constexpr u8 PREPARE_CUBE = 1 << 3;
    [[nodiscard]] u8 PrepareReadWork(Shader::TextureType texture_type) const noexcept;

    /// Same format, swizzle and subresources as Handle(), on the prepared depth snapshot.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE DepthFeedbackHandle(
        Shader::TextureType texture_type) const;

    /// Texture2DArray SRV (Texture2DMSArray on a multisampled image) of the stencil plane of the
    /// view's first level and layer, the value in every component, for blits that copy stencil.
    /// Null when the image has no stencil.
    /// Created on first use.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE StencilHandle() const;

    /// Texture2DMSArray SRV of the view's first layer, whatever layer that is, for blits from a
    /// multisampled image. Null for other images. Created on first use.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE MultisampleHandle() const;

    /// A sampler's border color as samples through this view return it (SampledBorderColor).
    [[nodiscard]] std::array<u32, 4> SampledBorder(const std::array<u32, 4>& raw) const noexcept {
        return SampledBorderColor(raw, srv_params.format, srv_params.mapping);
    }

private:
    /// What the per-type SRVs are created from.
    struct SrvParams {
        DXGI_FORMAT format{};
        UINT mapping{D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        u32 base_level{};
        u32 levels{1};
        u32 base_layer{};
        u32 layers{1};
        bool is_msaa{};
        D3D12_RESOURCE_DIMENSION dimension{D3D12_RESOURCE_DIMENSION_TEXTURE2D};
        u32 resource_layers{1};
    };

    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE CreateSrv(
        Shader::TextureType texture_type, ID3D12Resource* override_resource = nullptr) const;
    void Release();
    TextureCacheRuntime* runtime{};
    SlotVector<Image>* slot_images{};
    ID3D12Resource* image{};
    /// The resource the SRVs read: image, or one of the image's reinterpreted copies.
    ID3D12Resource* srv_resource{};
    SrvParams srv_params{};
    Shader::TextureType natural_type{Shader::TextureType::Color2D};
    mutable std::array<D3D12_CPU_DESCRIPTOR_HANDLE, Shader::NUM_TEXTURE_TYPES> srvs{};
    mutable std::unique_ptr<std::array<D3D12_CPU_DESCRIPTOR_HANDLE, Shader::NUM_TEXTURE_TYPES>>
        depth_feedback_srvs;
    mutable D3D12_CPU_DESCRIPTOR_HANDLE stencil_srv{};
    mutable D3D12_CPU_DESCRIPTOR_HANDLE multisample_srv{};
    D3D12_CPU_DESCRIPTOR_HANDLE uav{};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ID3D12Resource* rtv_copy{};
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_read_only{};
    u32 buffer_size{};
};

class ImageAlloc : public VideoCommon::ImageAllocBase {};

/// Whether block-compressed 2D arrays are decoded on the CPU (the default; boot.cfg
/// "bc_arrays=native" keeps them compressed). Applies to images created from now on.
void SetBcArrayDecode(bool enabled);

/// Which block-compressed 3D textures are decoded on the CPU like 2D arrays: 0 none (the
/// default), 1 BC6H only (boot.cfg "bc_3d=hdr"), 2 all ("bc_3d=decode"). The Series' texture
/// unit may read their depth slices from another place than the copy engine wrote, as it does
/// with the layers of BC 2D arrays. Unsigned BC6H volumes are held as R11G11B10. Applies to
/// images created from now on.
void SetBc3dDecode(u8 mode);

/// Whether ASTC images kept as RGBA8 are decoded by the compute shader (the default) rather than
/// the CPU. Applies to images created from now on.
void SetAstcGpuDecode(bool enabled);
/// Whether BC images kept as plain texels (SetBcArrayDecode, unaligned extents, the small guest
/// palette) are decoded by the compute shader (the default) rather than the CPU; BC6H always
/// takes the CPU. Applies to images created from now on.
void SetBcGpuDecode(bool enabled);
/// Large mipmapped ASTC textures leave out their top level, a quarter of the memory each: the
/// guest's level 1 becomes the resource's top ("astc_mip0=drop"; off by default). Shaders that
/// sample them see half the detail and textureSize reports half. Applies to images created from
/// now on.
void SetAstcDropTopLevel(bool enabled);
/// Block-linear color textures of 64 KiB and more unswizzled by a compute shader on upload (the
/// default) rather than the CPU ("gpu_unswizzle=0"). Applies to images created from now on.
void SetGpuUnswizzle(bool enabled);
/// Textures whose first upload the CPU wrote in place (SetCpuTextureWrites), the bytes written,
/// and the writes the driver refused (those went through staging).
struct InPlaceTextureStats {
    u64 images;
    u64 bytes;
    u64 refused;
};
[[nodiscard]] InPlaceTextureStats GetInPlaceTextureStats() noexcept;
/// Over the texture cap, each frame moves up to this many bytes of live images out of mostly
/// free heaps into free space of fuller ones, so the free heaps empty and trim releases them
/// ("heap_compaction_mib="; 0, the default, keeps them in place).
void SetHeapCompaction(u64 bytes_per_frame);
/// Images moved out of sparse heaps and their bytes.
struct HeapCompactionStats {
    u64 images;
    u64 bytes;
};
[[nodiscard]] HeapCompactionStats GetHeapCompactionStats() noexcept;
/// Diagnostic A/B for large compressed texture arrays (8+ layers), glitch hunt page:
/// own_memory moves each into a committed resource of its own; rewrite copies each out and back
/// in place once per content version.
void SetArrayOwnMemory(bool enabled);
void SetArrayRewrite(bool enabled);
/// Texture memory above which clean textures are evicted before the app runs short (0: none).
void SetTextureMemoryCap(u64 bytes);
/// Free app memory the textures leave alone; the cap grows into the headroom above it (0: off).
void SetTextureMemoryLine(u64 bytes);
/// The memory coordinator: the textures give way (idle ones evicted sooner, drained heaps freed).
void SetTextureYield(bool yield);
/// The texture heaps and this frame's cap, as of the last frame.
void GetTextureMemoryUse(u64& heap_bytes, u64& cap);
/// One-shot diagnostic: compare the first GPU BC3 result with the existing CPU pipeline.
void SetAstcGpuVerify(bool enabled);
/// Diagnostic ("stencil_blit_verify=1"): the first scaled depth-stencil blits read both stencil
/// planes back and log how the copy differs from the nearest-texel mapping the shader follows.
void SetStencilBlitVerify(bool enabled);
/// Diagnostic: wait for the GPU after every GPU ASTC upload (tells races from wrong results).
void SetAstcGpuSync(bool enabled);
/// Diagnostic: new scratch resources for every GPU ASTC upload (no reuse between images).
void SetAstcGpuFresh(bool enabled);
/// boot.cfg "depth_color_copy=direct": copies between a depth image and a color one (R16 texels
/// read as D16, R32F as D32F) use CopyTextureRegion directly, as before, instead of a depth draw
/// (color into depth) or a buffer (depth into color). Copies into depth hung the GPU on AMD (PC
/// and Series). For A/B only. 2 ("skip_in"), 3 ("skip_out") and 4 ("skip") leave out the copies
/// into depth, out of depth or both, to find which one the hang needs.
void SetDepthColorCopyMode(u32 mode);
/// Diagnostic ("min_max_filter=force"): filtered MIN/MAX sampler reductions go to the hardware
/// even when the device reports no support for them. Applies to runtimes created from now on.
void SetForceMinMaxFilter(bool enabled);
/// Diagnostic ("min_max_filter=off"): filtered MIN/MAX samplers the device cannot reduce filter
/// normally and no shader emulates the reduction. Wrong results, to time the emulation.
void SetSkipMinMaxFilter(bool enabled);
/// Diagnostic ("min_max_filter=emulate"): the shader emulates filtered MIN/MAX reductions even
/// when the device has them, so a desktop GPU times the path consoles without them take.
void SetEmulateMinMaxFilter(bool enabled);

class Sampler {
public:
    Sampler(TextureCacheRuntime& runtime, const Tegra::Texture::TSCEntry& config);
    ~Sampler();
    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;
    Sampler(Sampler&& other) noexcept;
    Sampler& operator=(Sampler&& other) noexcept;

    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Handle() const noexcept { return handle; }
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE HandleWithDefaultAnisotropy() const noexcept {
        return handle;
    }
    [[nodiscard]] bool HasAddedAnisotropy() const noexcept { return false; }

    /// Never reused by another sampler: SamplerHeap deduplicates tables by these keys.
    [[nodiscard]] u64 Key() const noexcept { return key; }
    /// The D3D12 filter it was created with (draw trace).
    [[nodiscard]] D3D12_FILTER Filter() const noexcept { return filter; }
    /// Everything it was created with, for the draw trace.
    [[nodiscard]] std::string Describe() const;
    /// What spirv_to_dxil's integer texture lowering emulates of this sampler, for a view whose
    /// last mip level (relative to the view) is last_level.
    [[nodiscard]] eden_integer_sampler_state IntegerState(u32 last_level) const;
    /// EDEN_SAMPLER_REDUCTION_* the shader must apply: the guest asked for a filtered MIN/MAX
    /// reduction this device cannot create, so the descriptor filters normally.
    [[nodiscard]] u32 EmulatedReduction() const noexcept { return emulated_reduction; }
    /// Axes (bit 0 u, bit 1 v) that mirror once and clamp to the border: D3D12 has no such mode, so
    /// the descriptor clamps to the border and the shader mirrors (MirrorBorderPass).
    [[nodiscard]] u32 MirrorBorderAxes() const noexcept { return mirror_border_axes; }

private:
    TextureCacheRuntime* runtime{};
    D3D12_CPU_DESCRIPTOR_HANDLE handle{};
    u64 key{};
    D3D12_FILTER filter{};
    D3D12_SAMPLER_DESC desc{};
    std::array<u64, 4> guest_raw{}; ///< Original TSC words: integer border bits, diagnostics.
    u32 emulated_reduction{}; ///< EDEN_SAMPLER_REDUCTION_*
    u32 emulated_filter{};    ///< EDEN_SAMPLER_FILTER_* bits, with emulated_reduction only
    u32 mirror_border_axes{};
};

class Framebuffer {
public:
    Framebuffer(TextureCacheRuntime&, std::span<ImageView*, NUM_RT> color_buffers,
                ImageView* depth_buffer, const VideoCommon::RenderTargets& key);

    /// RTVs by guest render target index, as the pipeline's RTVFormats: slot i is regs.rt[i]
    /// (like the Vulkan render pass), empty slots hold the null RTV.
    [[nodiscard]] std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> ColorTargets() const noexcept {
        return std::span{colors.data(), num_colors};
    }
    [[nodiscard]] bool HasColor(size_t index) const noexcept {
        return index < NUM_RT && color_images[index] != ImageId{};
    }
    /// Null when there is no depth buffer. read_only: the draw also samples it (see
    /// PrepareAttachments).
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE DepthTarget(bool read_only = false) const noexcept {
        return read_only && depth_read_only.ptr ? depth_read_only : depth;
    }
    [[nodiscard]] ImageId DepthImageId() const noexcept { return depth_image; }
    /// The texture cache's image slots (null when the framebuffer has no images).
    [[nodiscard]] SlotVector<Image>* Images() const noexcept { return images; }
    [[nodiscard]] ImageId ColorImageId(size_t index) const noexcept {
        return index < NUM_RT ? color_images[index] : ImageId{};
    }
    [[nodiscard]] VideoCommon::ImageViewId ColorViewId(size_t index) const noexcept {
        return color_views[index];
    }
    [[nodiscard]] bool HasStencil() const noexcept { return has_stencil; }
    /// RTV format of render target index (UNKNOWN when empty) and the DSV format.
    [[nodiscard]] DXGI_FORMAT ColorFormat(size_t index) const noexcept {
        return index < NUM_RT ? color_formats[index] : DXGI_FORMAT_UNKNOWN;
    }
    [[nodiscard]] DXGI_FORMAT DepthFormat() const noexcept { return depth_format; }
    /// Mip level and array layer a render target's view starts at (draw trace).
    [[nodiscard]] VideoCommon::SubresourceBase ColorBase(size_t index) const noexcept {
        return index < NUM_RT ? color_bases[index] : VideoCommon::SubresourceBase{};
    }
    /// Layers a render target's view covers, from ColorBase's layer.
    [[nodiscard]] u32 ColorLayers(size_t index) const noexcept {
        return index < NUM_RT ? color_layers[index] : 0;
    }
    /// Whether a render target's RTV is on one of the image's reinterpreted copies.
    [[nodiscard]] bool ColorOnCopy(size_t index) const noexcept {
        return ColorCopy(index) != nullptr;
    }
    /// The reinterpreted copy a render target's RTV is on; null when it is on the image.
    [[nodiscard]] ID3D12Resource* ColorCopy(size_t index) const noexcept {
        return index < NUM_RT ? color_copies[index] : nullptr;
    }
    [[nodiscard]] VideoCommon::SubresourceBase DepthBase() const noexcept { return depth_base; }
    [[nodiscard]] u32 DepthLayers() const noexcept { return depth_layers; }
    /// Texture cache image of a render target / the depth buffer; null when absent (draw trace).
    [[nodiscard]] const Image* ColorImage(size_t index) const noexcept;
    [[nodiscard]] const Image* DepthImage() const noexcept;
    /// Guest render targets bound with a view that has no RTV: draws to them are lost.
    [[nodiscard]] u32 MissingColorMask() const noexcept { return missing_colors; }
    /// Sample count of the attachments.
    [[nodiscard]] u32 Samples() const noexcept { return samples; }
    [[nodiscard]] VideoCommon::Extent2D Extent() const noexcept { return extent; }
    [[nodiscard]] bool IsRescaled() const noexcept { return is_rescaled; }

    /// Transitions the attachments to RENDER_TARGET and DEPTH_WRITE, or the depth buffer to
    /// DEPTH_SAMPLED_STATE when the draw also samples it (bind DepthTarget(true) then), with one
    /// ResourceBarrier call for all of them.
    /// color_targets: the color attachments the pipeline binds; the others are left as they
    /// are, since the draw neither writes nor binds them.
    void PrepareAttachments(Scheduler& scheduler, bool depth_sampled = false,
                            u8 color_targets = 0xFF) const;

private:
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, NUM_RT> colors{};
    std::array<ImageId, NUM_RT> color_images{};
    std::array<VideoCommon::ImageViewId, NUM_RT> color_views{};
    std::array<DXGI_FORMAT, NUM_RT> color_formats{};
    std::array<VideoCommon::SubresourceBase, NUM_RT> color_bases{};
    std::array<u32, NUM_RT> color_layers{};
    ImageId depth_image{};
    VideoCommon::SubresourceBase depth_base{};
    u32 depth_layers{};
    DXGI_FORMAT depth_format{DXGI_FORMAT_UNKNOWN};
    u32 samples{1};
    SlotVector<Image>* images{};
    D3D12_CPU_DESCRIPTOR_HANDLE depth{};
    D3D12_CPU_DESCRIPTOR_HANDLE depth_read_only{};
    u32 num_colors{};
    u32 missing_colors{};
    /// Per render target, the reinterpreted copy its RTV is on (null: the image).
    std::array<ID3D12Resource*, NUM_RT> color_copies{};
    VideoCommon::Extent2D extent{};
    bool has_stencil{};
    bool is_rescaled{};
};

struct TextureCacheParams {
    static constexpr bool ENABLE_VALIDATION = true;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = true;
    /// MSAA downloads need the resolve passes of phase 5.
    static constexpr bool HAS_MSAA_DOWNLOADS = false;
    /// Downloads are recorded on the GPU thread (CommitAsyncFlushes) and only read back on the fence
    /// thread; the synchronous mode would record and flush the command list from the fence thread.
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;

    using Runtime = TextureCacheRuntime;
    using Image = D3D12::Image;
    using ImageAlloc = D3D12::ImageAlloc;
    using ImageView = D3D12::ImageView;
    using Sampler = D3D12::Sampler;
    using Framebuffer = D3D12::Framebuffer;
    using AsyncBuffer = StagingBufferRef;
    using BufferType = ID3D12Resource*;
};

using TextureCache = VideoCommon::TextureCache<TextureCacheParams>;

} // namespace D3D12
