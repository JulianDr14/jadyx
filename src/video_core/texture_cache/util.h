// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <boost/container/small_vector.hpp>

#include "common/common_types.h"
#include "common/scratch_buffer.h"
#include "common/settings_enums.h"

#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/image_base.h"
#include "video_core/texture_cache/types.h"
#include "video_core/textures/texture.h"

namespace VideoCommon {

using Tegra::Texture::TICEntry;

using LevelArray = std::array<u32, MAX_MIP_LEVELS>;

struct OverlapResult {
    GPUVAddr gpu_addr;
    VAddr cpu_addr;
    SubresourceExtent resources;
};

[[nodiscard]] u32 CalculateGuestSizeInBytes(const ImageInfo& info) noexcept;

[[nodiscard]] u32 CalculateUnswizzledSizeBytes(const ImageInfo& info) noexcept;

/// How a backend wants unswizzled rows laid out in its staging memory. D3D12 copies only from
/// footprints whose rows are 256-byte aligned and whose subresources start 512-byte aligned;
/// unswizzling straight into that layout spares a repack that reads write-combined memory back.
struct HostRowLayout {
    u32 row_alignment = 1;   ///< bytes; each row of blocks starts at a multiple of this
    u32 level_alignment = 1; ///< bytes; each mip level starts at a multiple of this
};

/// Bytes UnswizzleImage writes for this image in the given layout (unaligned images and the
/// default layout: CalculateUnswizzledSizeBytes).
[[nodiscard]] u32 CalculateHostUnswizzledSizeBytes(const ImageInfo& info,
                                                   const HostRowLayout& host) noexcept;

[[nodiscard]] u32 CalculateConvertedSizeBytes(const ImageInfo& info) noexcept;

/// How ASTC 2D arrays are stored on D3D12. Recompressed BC arrays can be read from the wrong
/// place in some layers on the Series (the texture unit and the copy engine disagree), so:
///  - Auto (the default): BC, and the backend probes each new array's layers once
///    (WantsAstcArrayProbe); the shapes it catches misread are then kept as RGBA8, only those,
///    each up to the RGBA8 cap below.
///  - Rgba: every ASTC array as RGBA8 (four times the memory). boot.cfg only, for diagnosis.
///  - Bc: every ASTC array as BC, no probe. boot.cfg only, for diagnosis.
enum class AstcArrayMode : int { Auto = 0, Rgba = 1, Bc = 2 };
void SetAstcArrayMode(AstcArrayMode mode) noexcept;
[[nodiscard]] AstcArrayMode GetAstcArrayMode() noexcept;

/// The most one misread array may take as RGBA8 (per array, not a total): above it the array
/// stays BC, glitch included, rather than risk the memory limit. Set at boot.
inline constexpr u64 DEFAULT_ASTC_ARRAY_RGBA_CAP = 160ULL << 20;
void SetAstcArrayRgbaCap(u64 bytes) noexcept;
/// In game: the texture cache applies the new cap at its next frame and reloads the misread
/// arrays it moves between BC and RGBA8.
void RequestAstcArrayRgbaCap(u64 bytes) noexcept;

/// Whether the backend should probe this new image's layers (Auto mode, an ASTC 2D array kept as
/// BC).
[[nodiscard]] bool WantsAstcArrayProbe(const ImageInfo& info) noexcept;
/// The probe found layers of an array of this shape misread: queues the shape. Returns whether it
/// fits the cap (goes RGBA8); a shape over it is remembered, so a higher cap later moves it.
bool ReportAstcArrayMisread(const ImageInfo& info) noexcept;
/// Whether misread shapes or a new cap wait for the texture cache.
[[nodiscard]] bool HasPendingAstcArrayChange() noexcept;
/// The cap the pending change applies: the requested one, else the current.
[[nodiscard]] u64 PendingAstcArrayRgbaCap() noexcept;
/// Whether images of this shape change format once the pending change applies with `cap`.
[[nodiscard]] bool AstcArrayChangesWith(const ImageInfo& info, u64 cap) noexcept;
/// Applies the pending change with `cap`; the texture cache calls it once it dropped the images
/// AstcArrayChangesWith names, so no image changes format while it lives. Returns how many misread
/// shapes are RGBA8 from now on.
size_t CommitAstcArrayChange(u64 cap) noexcept;

/// Re-encodes the ASTC images that have no alpha to BC1 instead of BC3 when astc_recompression
/// asks for BC3: half the memory. Only for backends whose image formats follow
/// AstcRecompressionFor (D3D12); off by default.
void SetOpaqueAstcToBc1(bool enabled) noexcept;

/// True when a new ASTC image should be scanned for alpha (DetectOpaqueAstc) before it is made.
[[nodiscard]] bool WantsOpaqueAstcScan(const ImageInfo& info) noexcept;

/// Sets info.astc_opaque and info.astc_mask from the image's guest ASTC blocks
/// (Tegra::Texture::ASTC::ScanAlpha).
void DetectOpaqueAstc(ImageInfo& info, std::span<const u8> guest_blocks) noexcept;

/// The alpha mask an ASTC image is re-encoded as (BC4 holding the alpha, RGB forced to white or
/// black when sampled): info.astc_mask when the image would otherwise be BC3, else None.
[[nodiscard]] AstcMask AstcAlphaMaskFor(const ImageInfo& info) noexcept;

/// The ASTC re-encoding this image gets: astc_recompression, unless it is an array kept
/// uncompressed (SetAstcArrayRecompression), and BC1 for BC3 when the image has no alpha
/// (SetOpaqueAstcToBc1).
[[nodiscard]] Settings::AstcRecompression AstcRecompressionFor(const ImageInfo& info) noexcept;

[[nodiscard]] u32 CalculateLayerStride(const ImageInfo& info) noexcept;

[[nodiscard]] u32 CalculateLayerSize(const ImageInfo& info) noexcept;

[[nodiscard]] LevelArray CalculateMipLevelOffsets(const ImageInfo& info) noexcept;

[[nodiscard]] LevelArray CalculateMipLevelSizes(const ImageInfo& info) noexcept;

[[nodiscard]] boost::container::small_vector<u32, 16> CalculateSliceOffsets(const ImageInfo& info);

[[nodiscard]] boost::container::small_vector<SubresourceBase, 16> CalculateSliceSubresources(
    const ImageInfo& info);

[[nodiscard]] u32 CalculateLevelStrideAlignment(const ImageInfo& info, u32 level);

[[nodiscard]] VideoCore::Surface::PixelFormat PixelFormatFromTIC(
    const Tegra::Texture::TICEntry& config) noexcept;

[[nodiscard]] ImageViewType RenderTargetImageViewType(const ImageInfo& info) noexcept;

[[nodiscard]] boost::container::small_vector<ImageCopy, 16> MakeShrinkImageCopies(
    const ImageInfo& dst, const ImageInfo& src, SubresourceBase base, u32 up_scale = 1,
    u32 down_shift = 0);

[[nodiscard]] boost::container::small_vector<ImageCopy, 16> MakeReinterpretImageCopies(
    const ImageInfo& src, u32 up_scale = 1, u32 down_shift = 0);

[[nodiscard]] bool IsValidEntry(const Tegra::MemoryManager& gpu_memory, const TICEntry& config);

[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> UnswizzleImage(
    Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr, const ImageInfo& info,
    std::span<const u8> input, std::span<u8> output, const HostRowLayout& host = {});

void ConvertImage(std::span<const u8> input, const ImageInfo& info, std::span<u8> output,
                  std::span<BufferImageCopy> copies);

[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> FullDownloadCopies(
    const ImageInfo& info);

[[nodiscard]] Extent3D MipSize(Extent3D size, u32 level);

[[nodiscard]] Extent3D MipBlockSize(const ImageInfo& info, u32 level);

[[nodiscard]] boost::container::small_vector<SwizzleParameters, 16> FullUploadSwizzles(
    const ImageInfo& info);

void SwizzleImage(Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr, const ImageInfo& info,
                  std::span<const BufferImageCopy> copies, std::span<const u8> memory,
                  Common::ScratchBuffer<u8>& tmp_buffer);

/// For an image contiguous in device memory: needs no GPU address space.
void SwizzleImage(Tegra::MaxwellDeviceMemoryManager& device_memory, DAddr device_addr,
                  const ImageInfo& info, std::span<const BufferImageCopy> copies,
                  std::span<const u8> memory, Common::ScratchBuffer<u8>& tmp_buffer);

[[nodiscard]] bool IsBlockLinearSizeCompatible(const ImageInfo& new_info,
                                               const ImageInfo& overlap_info, u32 new_level,
                                               u32 overlap_level, bool strict_size) noexcept;

[[nodiscard]] bool IsPitchLinearSameSize(const ImageInfo& lhs, const ImageInfo& rhs,
                                         bool strict_size) noexcept;

[[nodiscard]] bool IsBlockLinearSizeCompatibleBPPRelaxed(const ImageInfo& lhs, const ImageInfo& rhs,
                                                         u32 lhs_level, u32 rhs_level) noexcept;

[[nodiscard]] std::optional<OverlapResult> ResolveOverlap(const ImageInfo& new_info,
                                                          GPUVAddr gpu_addr, VAddr cpu_addr,
                                                          const ImageBase& overlap,
                                                          bool strict_size, bool broken_views,
                                                          bool native_bgr);

[[nodiscard]] bool IsLayerStrideCompatible(const ImageInfo& lhs, const ImageInfo& rhs);

[[nodiscard]] std::optional<SubresourceBase> FindSubresource(const ImageInfo& candidate,
                                                             const ImageBase& image,
                                                             GPUVAddr candidate_addr,
                                                             RelaxedOptions options,
                                                             bool broken_views, bool native_bgr);

[[nodiscard]] bool IsSubresource(const ImageInfo& candidate, const ImageBase& image,
                                 GPUVAddr candidate_addr, RelaxedOptions options, bool broken_views,
                                 bool native_bgr);

/// How loosely two images over the same memory have to match to be aliases.
[[nodiscard]] RelaxedOptions AliasOptions(const ImageInfo& lhs, const ImageInfo& rhs) noexcept;

[[nodiscard]] bool IsSubCopy(const ImageInfo& candidate, const ImageBase& image,
                             GPUVAddr candidate_addr);

void DeduceBlitImages(ImageInfo& dst_info, ImageInfo& src_info, const ImageBase* dst,
                      const ImageBase* src);

[[nodiscard]] u32 MapSizeBytes(const ImageBase& image);

// TODO: Remove once Debian STABLE no longer has such outdated boost
// This is a gcc bug where ADL lookup fails for range niebloids of std::span<T>
// for any given type of the static_vector/small_vector, etc which makes a whole mess
// for anything using std::span<T> so we just do this terrible hack on older versions of
// GCC12 because people actually still use stable debian so... yeah
// One may say: "This is bad for performance" - to which I say, using GCC 12 you already know
// what kind of bs you will be dealing with anyways.
template<typename T, size_t N>
#if BOOST_VERSION >= 108100 || __GNUC__ > 12
[[nodiscard]] boost::container::small_vector<T, N> FixSmallVectorADL(const boost::container::small_vector<T, N>& v) {
    return v;
}
#else
[[nodiscard]] std::vector<T> FixSmallVectorADL(const boost::container::small_vector<T, N>& v) {
    std::vector<T> u;
    for (auto const& e : v)
        u.push_back(e);
    return u;
}
#endif

} // namespace VideoCommon
