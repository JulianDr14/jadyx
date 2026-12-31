// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <limits>
#include <optional>
#include <stdexcept>
#include <bit>
#include "common/container/unordered_map.h"
#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/settings.h"
#include "common/slot_vector.h"
#include "video_core/geometry_hunt.h"
#include "video_core/gpu_written_pages.h"
#include <fmt/format.h>
#include "video_core/control/channel_state.h"
#include "video_core/diagnostics/full_capture.h"
#include "video_core/dirty_flags.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/guest_memory.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/perf_counters.h"
#include "video_core/frame_trace.h"
#include "video_core/readback_trace.h"
#include "video_core/texture_cache/blit_coverage.h"
#include "video_core/texture_cache/formatter.h"
#include "video_core/texture_cache/gc_policy.h"
#include "video_core/texture_cache/image_limits.h"
#include "video_core/texture_cache/image_view_base.h"
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/texture_cache/texture_cache_base.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/decoders.h"

namespace VideoCommon {

using Tegra::Texture::TICEntry;
using Tegra::Texture::TSCEntry;
using VideoCore::Surface::GetFormatType;
using VideoCore::Surface::PixelFormat;
using VideoCore::Surface::SurfaceType;
using namespace Common::Literals;

namespace AliasCapture {
/// Diagnostic capture of depth images' alias traffic, the path depth pyramids take.
inline bool Wants(const ImageBase& image) {
    return FullCapture::Active() && GetFormatType(image.info.format) != SurfaceType::ColorTexture;
}

inline std::string Describe(const ImageBase& image) {
    return fmt::format("{{\"gpu\":{},\"format\":{},\"width\":{},\"height\":{},\"levels\":{},"
                       "\"layers\":{},\"tick\":{},\"flags\":{}}}",
                       image.gpu_addr, static_cast<u32>(image.info.format), image.info.size.width,
                       image.info.size.height, image.info.resources.levels,
                       image.info.resources.layers, image.modification_tick,
                       static_cast<u32>(image.flags));
}

inline std::string DescribeCopies(std::span<const ImageCopy> copies) {
    std::string out = "[";
    for (const ImageCopy& copy : copies) {
        fmt::format_to(std::back_inserter(out),
                       "{}{{\"src_level\":{},\"dst_level\":{},\"layers\":{},\"width\":{},"
                       "\"height\":{},\"blocks\":{}}}",
                       out.size() > 1 ? "," : "", copy.src_subresource.base_level,
                       copy.dst_subresource.base_level, copy.src_subresource.num_layers,
                       copy.extent.width, copy.extent.height, copy.extent_in_blocks);
    }
    return out + "]";
}
} // namespace AliasCapture

template <class P>
TextureCache<P>::TextureCache(Runtime& runtime_, Tegra::MaxwellDeviceMemoryManager& device_memory_)
    : runtime{runtime_}, device_memory{device_memory_} {
    // Configure null sampler
    TSCEntry sampler_descriptor{};
    sampler_descriptor.min_filter.Assign(Tegra::Texture::TextureFilter::Linear);
    sampler_descriptor.mag_filter.Assign(Tegra::Texture::TextureFilter::Linear);
    sampler_descriptor.mipmap_filter.Assign(Tegra::Texture::TextureMipmapFilter::Linear);
    sampler_descriptor.cubemap_anisotropy.Assign(1);

    // These values were chosen based on typical peak swizzle data sizes seen in some titles
    constexpr size_t SWIZZLE_DATA_BUFFER_INITIAL_CAPACITY = 8_MiB;
    constexpr size_t UNSWIZZLE_DATA_BUFFER_INITIAL_CAPACITY = 1_MiB;
    swizzle_data_buffer.resize_destructive(SWIZZLE_DATA_BUFFER_INITIAL_CAPACITY);
    unswizzle_data_buffer.resize_destructive(UNSWIZZLE_DATA_BUFFER_INITIAL_CAPACITY);

    // Make sure the first index is reserved for the null resources
    // This way the null resource becomes a compile time constant
    void(slot_images.insert(NullImageParams{}));
    void(slot_image_views.insert(runtime, NullImageViewParams{}));
    void(slot_samplers.insert(runtime, sampler_descriptor));

    if constexpr (HAS_DEVICE_MEMORY_INFO) {
        const s64 device_local_memory = static_cast<s64>(runtime.GetDeviceLocalMemory());
        const s64 min_spacing_expected = device_local_memory - 1_GiB;
        const s64 min_spacing_critical = device_local_memory - 512_MiB;
        const s64 mem_threshold = (std::min)(device_local_memory, TARGET_THRESHOLD);
        const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
        const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
        expected_memory = static_cast<u64>(
            (std::max)((std::min)(device_local_memory - min_vacancy_expected, min_spacing_expected),
                     DEFAULT_EXPECTED_MEMORY));
        critical_memory = static_cast<u64>(
            (std::max)((std::min)(device_local_memory - min_vacancy_critical, min_spacing_critical),
                     DEFAULT_CRITICAL_MEMORY));
        minimum_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
    } else {
        expected_memory = DEFAULT_EXPECTED_MEMORY + 512_MiB;
        critical_memory = DEFAULT_CRITICAL_MEMORY + 1_GiB;
        minimum_memory = 0;
    }

    const bool gpu_unswizzle_enabled = Settings::values.gpu_unswizzle_enabled.GetValue();

    if (gpu_unswizzle_enabled) {
        switch (Settings::values.gpu_unswizzle_texture_size.GetValue()) {
            case Settings::GpuUnswizzleSize::VerySmall:    gpu_unswizzle_maxsize = 16_MiB; break;
            case Settings::GpuUnswizzleSize::Small:        gpu_unswizzle_maxsize = 32_MiB; break;
            case Settings::GpuUnswizzleSize::Normal:       gpu_unswizzle_maxsize = 128_MiB; break;
            case Settings::GpuUnswizzleSize::Large:        gpu_unswizzle_maxsize = 256_MiB; break;
            case Settings::GpuUnswizzleSize::VeryLarge:    gpu_unswizzle_maxsize = 512_MiB; break;
            default:                                       gpu_unswizzle_maxsize = 128_MiB; break;
        }

        switch (Settings::values.gpu_unswizzle_stream_size.GetValue()) {
            case Settings::GpuUnswizzle::VeryLow: swizzle_chunk_size = 4_MiB; break;
            case Settings::GpuUnswizzle::Low:     swizzle_chunk_size = 8_MiB; break;
            case Settings::GpuUnswizzle::Normal:  swizzle_chunk_size = 16_MiB; break;
            case Settings::GpuUnswizzle::Medium:  swizzle_chunk_size = 32_MiB; break;
            case Settings::GpuUnswizzle::High:    swizzle_chunk_size = 64_MiB; break;
            default:                              swizzle_chunk_size = 16_MiB;
        }

        switch (Settings::values.gpu_unswizzle_chunk_size.GetValue()) {
            case Settings::GpuUnswizzleChunk::VeryLow: swizzle_slices_per_batch = 32; break;
            case Settings::GpuUnswizzleChunk::Low:     swizzle_slices_per_batch = 64; break;
            case Settings::GpuUnswizzleChunk::Normal:  swizzle_slices_per_batch = 128; break;
            case Settings::GpuUnswizzleChunk::Medium:  swizzle_slices_per_batch = 256; break;
            case Settings::GpuUnswizzleChunk::High:    swizzle_slices_per_batch = 512; break;
            default:                                   swizzle_slices_per_batch = 128;
        }
    } else {
        gpu_unswizzle_maxsize = 0;
        swizzle_chunk_size = 0;
        swizzle_slices_per_batch = 0;
    }
}

template <class P>
void TextureCache<P>::RunGarbageCollector() {
    const VideoCore::Perf::ScopedTimer gc_timer{VideoCore::Perf::Counter::CacheGcUs,
                                                VideoCore::Perf::Counter::CacheGcRuns};
    const VideoCore::FrameTrace::ScopedSpan trace_gc{
        VideoCore::FrameTrace::Event::TextureGcLong, frame_tick};
    VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcPressure,
                                total_used_memory, critical_memory);
    bool high_priority_mode = false;
    bool aggressive_mode = false;
    u64 ticks_to_destroy = 0;
    size_t num_iterations = 0;
    size_t downloads_left = SIZE_MAX;
    u64 time_budget_us = 0;
    bool backend_policy = false;
    bool sparse_only = false;
    auto gc_start = std::chrono::steady_clock::time_point{};
    const auto Configure = [&](bool allow_aggressive) {
        high_priority_mode = total_used_memory >= expected_memory;
        aggressive_mode = allow_aggressive && total_used_memory >= critical_memory;
        ticks_to_destroy = aggressive_mode ? 10ULL : high_priority_mode ? 25ULL : 50ULL;
        num_iterations = aggressive_mode ? 40 : (high_priority_mode ? 20 : 10);
        if constexpr (requires { runtime.GetTextureGcPolicy(allow_aggressive); }) {
            if (const auto policy = runtime.GetTextureGcPolicy(allow_aggressive)) {
                backend_policy = true;
                high_priority_mode = policy->high_priority;
                aggressive_mode = policy->aggressive;
                ticks_to_destroy = policy->min_age;
                num_iterations = policy->iterations;
                time_budget_us = policy->time_budget_us;
                if (time_budget_us != 0 && gc_start == std::chrono::steady_clock::time_point{})
                    gc_start = std::chrono::steady_clock::now();
                downloads_left = policy->max_downloads;
            }
        }
    };
    const auto Cleanup = [this, &num_iterations, &high_priority_mode, &aggressive_mode,
                          &downloads_left, &time_budget_us, &backend_policy, &gc_start,
                          &sparse_only](ImageId image_id) {
        if (num_iterations == 0 || (time_budget_us != 0 &&
            std::chrono::steady_clock::now() - gc_start >= std::chrono::microseconds{time_budget_us})) {
            return true;
        }
        if constexpr (requires(const Image& image) { runtime.InSparseHeap(image); }) {
            if (sparse_only && !runtime.InSparseHeap(slot_images[image_id])) {
                return false;
            }
        }
        // Under pressure with a time budget, the images kept do not use up the iterations: the
        // oldest entries are often render targets that stay, and counting them held the walk on
        // the same few each frame, never reaching the clean textures behind them.
        const bool count_kept = time_budget_us == 0 || !high_priority_mode;
        if (count_kept) --num_iterations;
        auto& image = slot_images[image_id];
        if (True(image.flags & ImageFlagBits::IsDecoding)) {
            return false;
        }
        const bool must_download = IsDownloadable(image) && False(image.flags & ImageFlagBits::BadOverlap);
        if ((!aggressive_mode && True(image.flags & ImageFlagBits::CostlyLoad)) ||
            (!high_priority_mode && !sparse_only && must_download)) {
            ++diag_gc[must_download ? 2 : 3];
            return false;
        }
        if (must_download && downloads_left == 0) {
            ++diag_gc[2];
            return false;
        }
        if (!count_kept) --num_iterations;
        ++diag_gc[0];
        diag_sparse_evicted += sparse_only;
        diag_gc[1] += must_download;
        if (must_download) --downloads_left;
        if (must_download) {
            VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcImageInfo,
                                        image.unswizzled_size_bytes, image.gpu_addr);
            VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcImageFormat,
                                        static_cast<u64>(image.info.format), image.gpu_addr);
            const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
            if constexpr (requires(typename P::AsyncBuffer& map) {
                runtime.PrepareGcDownload(image, copies, map);
                runtime.CompleteGcDownload(image);
            }) {
                typename P::AsyncBuffer map{};
                if (!runtime.PrepareGcDownload(image, copies, map)) return false;
                {
                    const VideoCore::FrameTrace::ScopedSpan trace_swizzle{
                        VideoCore::FrameTrace::Event::TextureGcSwizzle, image.gpu_addr};
                    const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
                    WriteBack(image, copies, map.mapped_span);
                }
                runtime.CompleteGcDownload(image);
            } else {
                auto map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
                image.DownloadMemory(map, copies);
                runtime.Finish();
                const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
                WriteBack(image, copies, map.mapped_span);
            }
        }
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureEvict,
                                    image.gpu_addr,
                                    static_cast<u64>(image.guest_size_bytes) |
                                        (must_download ? (1ULL << 63) : 0));
        const VideoCore::FrameTrace::ScopedSpan trace_release{
            VideoCore::FrameTrace::Event::TextureGcRelease, image.gpu_addr};
        if (True(image.flags & ImageFlagBits::Tracked)) {
            UntrackImage(image, image_id);
        }
        gc_evicted_at[image.gpu_addr] = frame_tick;
        NoteImageDeleted(image, must_download ? ImageDeleteReason::EvictedWithDownload
                                              : ImageDeleteReason::Evicted);
        UnregisterImage(image_id);
        DeleteImage(image_id, image.scale_tick > frame_tick + 5);
        if (!backend_policy && aggressive_mode && total_used_memory < critical_memory) {
            num_iterations >>= 2;
            aggressive_mode = false;
        } else if (!backend_policy && high_priority_mode && total_used_memory < expected_memory) {
            num_iterations >>= 1;
            high_priority_mode = false;
        }
        return false;
    };
    Configure(false);
    if constexpr (requires { runtime.HasSparseHeaps(); }) {
        // Over the cap, the idle images in mostly free heaps go first, render targets too: the
        // oldest-first walk spread its evictions over every heap and emptied none of them.
        if (runtime.HasSparseHeaps() && frame_tick >= ticks_to_destroy) {
            const size_t iterations = num_iterations;
            const size_t downloads = downloads_left;
            sparse_only = true;
            downloads_left = SPARSE_GC_DOWNLOADS;
            lru_cache.ForEachItemBelow(frame_tick - ticks_to_destroy, Cleanup);
            sparse_only = false;
            num_iterations = iterations;
            downloads_left = downloads;
        }
    }
    if constexpr (requires(Image& image) { runtime.RelocateImage(image); }) {
        CompactSparseHeaps();
    }
    if (frame_tick >= ticks_to_destroy)
        lru_cache.ForEachItemBelow(frame_tick - ticks_to_destroy, Cleanup);
    if (backend_policy || total_used_memory >= critical_memory) {
        Configure(true);
        if (aggressive_mode && frame_tick >= ticks_to_destroy)
            lru_cache.ForEachItemBelow(frame_tick - ticks_to_destroy, Cleanup);
    }
}

template <class P>
void TextureCache<P>::CompactSparseHeaps() {
    if constexpr (requires(Image& image) { runtime.RelocateImage(image); }) {
        // What the sparse pass kept there (in use, or costly to load) moves instead, so the
        // heap empties without evicting it.
        u64 budget = runtime.HeapCompactionBudget();
        if (budget == 0) return;
        lru_cache.ForEachItemBelow(frame_tick, [&](ImageId image_id) {
            Image& image = slot_images[image_id];
            if (True(image.flags & (ImageFlagBits::IsDecoding | ImageFlagBits::Rescaled))) {
                return false;
            }
            if (!runtime.RelocateImage(image)) return false;
            ReleaseImageViews(image);
            const u64 bytes = HostSizeBytes(image);
            budget = bytes >= budget ? 0 : budget - bytes;
            return budget == 0;
        });
    }
}

template <class P>
void TextureCache<P>::TickFrame() {
    // If we can obtain the memory info, use it instead of the estimate.
    if (runtime.CanReportMemoryUsage()) {
        total_used_memory = runtime.GetDeviceMemoryUsage();
    }
    if (total_used_memory > minimum_memory) {
        RunGarbageCollector();
    }
    if constexpr (requires { runtime.PollAstcArrayProbes(); }) {
        runtime.PollAstcArrayProbes();
    }
    // The ASTC array format is read per upload, so it only changes here, under the cache lock,
    // together with dropping the arrays made with the old one. Waits while any of them decodes.
    const auto drop_astc_arrays = [&](auto&& matches, auto&& commit) {
        std::vector<ImageId> arrays;
        bool decoding = false;
        lru_cache.ForEachItemBelow(frame_tick + 1, [&](ImageId image_id) {
            Image& image = slot_images[image_id];
            if (!IsPixelFormatASTC(image.info.format) ||
                (image.info.resources.layers <= 1 && image.info.size.depth <= 1) ||
                !matches(image.info)) {
                return false;
            }
            if (True(image.flags & ImageFlagBits::IsDecoding)) {
                decoding = true;
                return true;
            }
            arrays.push_back(image_id);
            return false;
        });
        if (decoding || !commit()) {
            return std::optional<size_t>{};
        }
        for (const ImageId image_id : arrays) {
            Image& image = slot_images[image_id];
            if (True(image.flags & ImageFlagBits::Tracked)) {
                UntrackImage(image, image_id);
            }
            NoteImageDeleted(image, ImageDeleteReason::Evicted);
            UnregisterImage(image_id);
            DeleteImage(image_id);
        }
        return std::optional<size_t>{arrays.size()};
    };
    if (HasPendingAstcArrayChange()) {
        const u64 cap = PendingAstcArrayRgbaCap();
        size_t rgba_shapes = 0;
        const auto dropped = drop_astc_arrays(
            [cap](const ImageInfo& info) { return AstcArrayChangesWith(info, cap); }, [&] {
                rgba_shapes = CommitAstcArrayChange(cap);
                return true;
            });
        if (dropped) {
            LOG_INFO(HW_GPU, "ASTC arrays: RGBA8 cap {} MiB, {} misread shapes as RGBA8, {} arrays "
                     "dropped to reload", cap >> 20, rgba_shapes, *dropped);
        }
    }
    if constexpr (requires(Image& image) { runtime.ArrayExperiment(image); }) {
        if (runtime.ArrayExperimentsOn()) {
            lru_cache.ForEachItemBelow(frame_tick + 1, [&](ImageId image_id) {
                Image& image = slot_images[image_id];
                if (True(image.flags & (ImageFlagBits::IsDecoding | ImageFlagBits::Rescaled))) {
                    return false;
                }
                if (runtime.ArrayExperiment(image)) ReleaseImageViews(image);
                return false;
            });
        }
    }
    sentenced_images.Tick();
    sentenced_framebuffers.Tick();
    sentenced_image_view.Tick();
    TickAsyncDecode();
    TickAsyncUnswizzle();
    static auto last_diag = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now(); now - last_diag >= std::chrono::seconds(2)) {
        last_diag = now;
        std::erase_if(gc_evicted_at, [this](const auto& entry) {
            return frame_tick > entry.second + GC_RELOAD_WINDOW;
        });
        LOG_INFO(HW_GPU, "Texture cache diag: {} resized replaced, {} overlaps reclaimed; joins none {} resolved {} "
                 "left {} right {} bad {} ignored {}; gc evicted {} (downloaded {}), skipped "
                 "download {} costly {}, from sparse heaps {}; reloaded within {} frames {} ({} MiB); used {} MiB "
                 "expected {} critical {} images {}",
                 replaced_resized_images, reclaimed_overlaps, diag_join[0], diag_join[1], diag_join[2],
                 diag_join[3], diag_join[4], diag_join[5], diag_gc[0], diag_gc[1], diag_gc[2],
                 diag_gc[3], diag_sparse_evicted, GC_RELOAD_WINDOW, diag_reload[0], diag_reload[1] >> 20,
                 total_used_memory >> 20, expected_memory >> 20, critical_memory >> 20,
                 slot_images.size());
    }

    runtime.TickFrame();
    ++frame_tick;
    ReportImageChurn();
    ReportLiveImages();

    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        for (auto& buffer : async_buffers_death_ring) {
            runtime.FreeDeferredStagingBuffer(buffer);
        }
        async_buffers_death_ring.clear();
    }
}

template <class P>
const typename P::ImageView& TextureCache<P>::GetImageView(ImageViewId id) const noexcept {
    return slot_image_views[id];
}

template <class P>
typename P::ImageView& TextureCache<P>::GetImageView(ImageViewId id) noexcept {
    return slot_image_views[id];
}

template <class P>
typename P::ImageView& TextureCache<P>::GetImageView(u32 index) noexcept {
    // Not compute!
    const auto image_view_id = VisitImageView(index, false);
    return slot_image_views[image_view_id];
}

template <class P>
void TextureCache<P>::MarkModification(ImageId id) noexcept {
    MarkModification(slot_images[id]);
}

template <class P>
void TextureCache<P>::FillImageViews(std::span<ImageViewInOut> views, bool compute, bool blacklist) {
    bool has_blacklisted = false;
    do {
        has_deleted_images = false;
        if (blacklist) {
            has_blacklisted = false;
        }
        for (ImageViewInOut& view : views) {
            view.id = VisitImageView(view.index, compute);
            if (blacklist) {
                if (view.blacklist && view.id != NULL_IMAGE_VIEW_ID) {
                    const ImageViewBase& image_view = slot_image_views[view.id];
                    auto& image = slot_images[image_view.image_id];
                    has_blacklisted |= ScaleDown(image);
                    image.scale_rating = 0;
                }
            }
        }
    } while (has_deleted_images || (blacklist && has_blacklisted));
}

template <class P>
void TextureCache<P>::CheckFeedbackLoop(std::span<const ImageViewInOut> views) {
    if (!Settings::values.barrier_feedback_loops.GetValue()) {
        return;
    }

    if (render_targets_serial == last_feedback_loop_serial &&
        texture_bindings_serial == last_feedback_texture_serial) {
        if (last_feedback_loop_result) {
            runtime.BarrierFeedbackLoop();
        }
        return;
    }

    if (rt_active_mask == 0) {
        last_feedback_loop_serial = render_targets_serial;
        last_feedback_texture_serial = texture_bindings_serial;
        last_feedback_loop_result = false;
        return;
    }
    const u32 depth_bit = 1u << NUM_RT;
    const bool depth_active = (rt_active_mask & depth_bit) != 0;

    const bool requires_barrier = [&] {
        for (const auto& view : views) {
            if (!view.id) {
                continue;
            }

            {
                bool is_continue = false;
                for (size_t i = 0; i < 8; ++i)
                    is_continue |= (rt_active_mask & (1u << i)) && view.id == render_targets.color_buffer_ids[i];
                if (is_continue)
                    continue;
            }

            if (depth_active && view.id == render_targets.depth_buffer_id)
                continue;

            const ImageId view_image_id = slot_image_views[view.id].image_id;
            {
                bool is_continue = false;
                for (size_t i = 0; i < 8; ++i)
                    is_continue |= (rt_active_mask & (1u << i)) && view_image_id == rt_image_id[i];
                if (is_continue)
                    continue;
            }
            if (depth_active && view_image_id == rt_depth_image_id) {
                return true;
            }
        }

        return false;
    }();

    last_feedback_loop_serial = render_targets_serial;
    last_feedback_texture_serial = texture_bindings_serial;
    last_feedback_loop_result = requires_barrier;
    if (requires_barrier) {
        runtime.BarrierFeedbackLoop();
    }
}

template <class P>
typename P::Sampler* TextureCache<P>::GetSampler(u32 index, bool compute) {
    return &slot_samplers[GetSamplerId(index, compute)];
}

template <class P>
SamplerId TextureCache<P>::GetSamplerId(u32 index, bool compute) {
    auto& table = compute ? channel_state->compute_sampler_table : channel_state->graphics_sampler_table;
    if (index > table.current_limit) {
        LOG_DEBUG(HW_GPU, "Invalid sampler index={}", index);
        return NULL_SAMPLER_ID;
    }
    auto const map_index = index | (compute ? Common::SlotId::TAGGED_VALUE : 0);
    auto const [descriptor, is_new] = table.Read(*gpu_memory, index);
    if (is_new) {
        graphics_table_generation += compute ? 0 : 1;
        auto const id = FindSampler(descriptor, compute);
        channel_state->sampler_ids.insert_or_assign(map_index, id);
        return id;
    }
    return channel_state->sampler_ids.find(map_index)->second;
}

template <class P>
const typename P::Sampler& TextureCache<P>::GetSampler(SamplerId id) const noexcept {
    return slot_samplers[id];
}

template <class P>
typename P::Sampler& TextureCache<P>::GetSampler(SamplerId id) noexcept {
    return slot_samplers[id];
}

template <class P>
void TextureCache<P>::SynchronizeDescriptors(bool compute) {
    if (compute) {
        const bool linked_tsc = kepler_compute->launch_description.linked_tsc;
        const u32 tic_limit = kepler_compute->regs.tic.limit;
        const u32 tsc_limit = linked_tsc ? tic_limit : kepler_compute->regs.tsc.limit;
        bool bindings_changed = false;
        if (channel_state->compute_sampler_table.Synchronize(kepler_compute->regs.tsc.Address(), tsc_limit))
            bindings_changed = true;
        if (channel_state->compute_image_table.Synchronize(kepler_compute->regs.tic.Address(), tic_limit))
            bindings_changed = true;
        if (bindings_changed) {
            ++texture_bindings_serial;
        }
    } else {
        const bool linked_tsc = maxwell3d->regs.sampler_binding == Tegra::Engines::Maxwell3D::Regs::SamplerBinding::ViaHeaderBinding;
        const u32 tic_limit = maxwell3d->regs.tex_header.limit;
        const u32 tsc_limit = linked_tsc ? tic_limit : maxwell3d->regs.tex_sampler.limit;
        bool bindings_changed = false;
        if (channel_state->graphics_sampler_table.Synchronize(maxwell3d->regs.tex_sampler.Address(), tsc_limit))
            bindings_changed = true;
        if (channel_state->graphics_image_table.Synchronize(maxwell3d->regs.tex_header.Address(), tic_limit))
            bindings_changed = true;
        if (bindings_changed) {
            ++texture_bindings_serial;
        }
    }
}

template <class P>
bool TextureCache<P>::RescaleRenderTargets() {
    auto& flags = maxwell3d->dirty.flags;
    u32 scale_rating = 0;
    bool rescaled = false;
    std::array<ImageId, NUM_RT> tmp_color_images{};
    ImageId tmp_depth_image{};
    do {
        flags[Dirty::RenderTargets] = false;

        has_deleted_images = false;
        // Render target control is used on all render targets, so force look ups when this one is
        // up
        const bool force = flags[Dirty::RenderTargetControl];
        flags[Dirty::RenderTargetControl] = false;

        scale_rating = 0;
        bool any_rescaled = false;
        bool can_rescale = true;
        const auto check_rescale = [&](ImageViewId view_id, ImageId& id_save) {
            if (view_id != NULL_IMAGE_VIEW_ID && view_id != ImageViewId{}) {
                const auto& view = slot_image_views[view_id];
                const auto image_id = view.image_id;
                id_save = image_id;
                auto& image = slot_images[image_id];
                can_rescale &= ImageCanRescale(image);
                any_rescaled |= True(image.flags & ImageFlagBits::Rescaled) ||
                                GetFormatType(image.info.format) != SurfaceType::ColorTexture;
                scale_rating = std::max<u32>(scale_rating, image.scale_tick <= frame_tick
                                                               ? image.scale_rating + 1U
                                                               : image.scale_rating);
            } else {
                id_save = CORRUPT_ID;
            }
        };
        for (size_t index = 0; index < NUM_RT; ++index) {
            ImageViewId& color_buffer_id = render_targets.color_buffer_ids[index];
            if (flags[Dirty::ColorBuffer0 + index] || force) {
                flags[Dirty::ColorBuffer0 + index] = false;
                BindRenderTarget(&color_buffer_id, FindColorBuffer(index));
            }
            check_rescale(color_buffer_id, tmp_color_images[index]);
        }
        if (flags[Dirty::ZetaBuffer] || force) {
            flags[Dirty::ZetaBuffer] = false;
            BindRenderTarget(&render_targets.depth_buffer_id, FindDepthBuffer());
        }
        check_rescale(render_targets.depth_buffer_id, tmp_depth_image);

        if (can_rescale) {
            rescaled = any_rescaled || scale_rating >= 2;
            const auto scale_up = [this](ImageId image_id) {
                if (image_id != CORRUPT_ID) {
                    Image& image = slot_images[image_id];
                    ScaleUp(image);
                }
            };
            if (rescaled) {
                for (size_t index = 0; index < NUM_RT; ++index) {
                    scale_up(tmp_color_images[index]);
                }
                scale_up(tmp_depth_image);
                scale_rating = 2;
            }
        } else {
            rescaled = false;
            const auto scale_down = [this](ImageId image_id) {
                if (image_id != CORRUPT_ID) {
                    Image& image = slot_images[image_id];
                    ScaleDown(image);
                }
            };
            for (size_t index = 0; index < NUM_RT; ++index) {
                scale_down(tmp_color_images[index]);
            }
            scale_down(tmp_depth_image);
            scale_rating = 1;
        }
    } while (has_deleted_images);
    const auto set_rating = [this, scale_rating](ImageId image_id) {
        if (image_id != CORRUPT_ID) {
            Image& image = slot_images[image_id];
            image.scale_rating = scale_rating;
            if (image.scale_tick <= frame_tick) {
                image.scale_tick = frame_tick + 1;
            }
        }
    };
    for (size_t index = 0; index < NUM_RT; ++index) {
        set_rating(tmp_color_images[index]);
    }
    set_rating(tmp_depth_image);

    return rescaled;
}

template <class P>
void TextureCache<P>::UpdateRenderTargets(bool is_clear) {
    using namespace VideoCommon::Dirty;
    auto& flags = maxwell3d->dirty.flags;
    if (!flags[Dirty::RenderTargets]) {
        if (!is_clear && rt_prepared_valid && rt_prepared_epoch == binding_epoch &&
            rt_prepared_frame == frame_tick && rt_prepared_engine == maxwell3d) {
            VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::RenderTargetEarlyOuts, 1);
            return;
        }
        for (size_t index = 0; index < NUM_RT; ++index) {
            ImageViewId& color_buffer_id = render_targets.color_buffer_ids[index];
            PrepareImageView(color_buffer_id, true, is_clear && IsFullClear(color_buffer_id));
        }
        const ImageViewId depth_buffer_id = render_targets.depth_buffer_id;
        PrepareImageView(depth_buffer_id, true, is_clear && IsFullClear(depth_buffer_id));
        RecordPreparedRenderTargets();
        return;
    }

    const VideoCommon::RenderTargets previous_render_targets = render_targets;
    const bool rescaled = RescaleRenderTargets();
    if (is_rescaling != rescaled) {
        flags[Dirty::RescaleViewports] = true;
        flags[Dirty::RescaleScissors] = true;
        is_rescaling = rescaled;
    }

    for (size_t index = 0; index < NUM_RT; ++index) {
        ImageViewId& color_buffer_id = render_targets.color_buffer_ids[index];
        PrepareImageView(color_buffer_id, true, is_clear && IsFullClear(color_buffer_id));
    }
    const ImageViewId depth_buffer_id = render_targets.depth_buffer_id;

    PrepareImageView(depth_buffer_id, true, is_clear && IsFullClear(depth_buffer_id));

    rt_active_mask = 0;
    rt_image_id = {};
    for (size_t i = 0; i < rt_image_id.size(); ++i) {
        if (ImageViewId const view = render_targets.color_buffer_ids[i]; view) {
            rt_active_mask |= 1u << i;
            rt_image_id[i] = slot_image_views[view].image_id;
        }
    }
    if (depth_buffer_id) {
        rt_active_mask |= (1u << NUM_RT);
        rt_depth_image_id = slot_image_views[depth_buffer_id].image_id;
    } else {
        rt_depth_image_id = ImageId{};
    }

    for (size_t index = 0; index < NUM_RT; ++index) {
        render_targets.draw_buffers[index] = static_cast<u8>(maxwell3d->regs.rt_control.Map(index));
    }
    u32 up_scale = 1;
    u32 down_shift = 0;
    if (is_rescaling) {
        up_scale = Settings::values.resolution_info.up_scale;
        down_shift = Settings::values.resolution_info.down_shift;
    }
    render_targets.size = Extent2D{
        (maxwell3d->regs.surface_clip.width * up_scale) >> down_shift,
        (maxwell3d->regs.surface_clip.height * up_scale) >> down_shift,
    };
    render_targets.is_rescaled = is_rescaling;

    if (render_targets != previous_render_targets) {
        ++render_targets_serial;
    }

    flags[Dirty::DepthBiasGlobal] = true;
    RecordPreparedRenderTargets();
}

template <class P>
void TextureCache<P>::RecordPreparedRenderTargets() {
    // Preparing an attachment again only marks it modified once more. That changes nothing while
    // it has no aliases (whose sync order the tick decides), holds no CPU writes to upload and is
    // still marked GPU-modified; anything that could change one of those bumps binding_epoch.
    const auto settled = [this](ImageViewId id) {
        if (!id) {
            return true;
        }
        const ImageViewBase& view = slot_image_views[id];
        if (view.IsBuffer()) {
            return true;
        }
        if (!view.image_id) {
            return false;
        }
        const ImageBase& image = slot_images[view.image_id];
        return image.aliased_images.empty() && False(image.flags & ImageFlagBits::CpuModified) &&
               True(image.flags & ImageFlagBits::GpuModified);
    };
    bool valid = RenderTargetEarlyOut() && settled(render_targets.depth_buffer_id);
    for (size_t index = 0; valid && index < NUM_RT; ++index) {
        valid = settled(render_targets.color_buffer_ids[index]);
    }
    rt_prepared_valid = valid;
    rt_prepared_epoch = binding_epoch;
    rt_prepared_frame = frame_tick;
    rt_prepared_engine = maxwell3d;
}

template <class P>
typename P::Framebuffer* TextureCache<P>::GetFramebuffer() {
    if (last_framebuffer_id && last_framebuffer_serial == render_targets_serial) {
        return &slot_framebuffers[last_framebuffer_id];
    }
    const FramebufferId framebuffer_id = GetFramebufferId(render_targets);
    last_framebuffer_id = framebuffer_id;
    last_framebuffer_serial = render_targets_serial;
    return &slot_framebuffers[framebuffer_id];
}

template <class P>
ImageViewId TextureCache<P>::VisitImageView(u32 index, bool compute) {
    auto& table = compute ? channel_state->compute_image_table : channel_state->graphics_image_table;
    if (index > table.current_limit) {
        LOG_DEBUG(HW_GPU, "Invalid image view index={}", index);
        return NULL_IMAGE_VIEW_ID;
    }
    auto const map_index = index | (compute ? Common::SlotId::TAGGED_VALUE : 0);
    // Is new (on the tegra engine side)?
    auto const [descriptor, is_new] = table.Read(*gpu_memory, index);
    if (is_new) {
        graphics_table_generation += compute ? 0 : 1;
        if (IsValidEntry(*gpu_memory, descriptor)) {
            // Is new (registered view) on the texture cache side?
            const auto [pair, is_new_tc] = channel_state->image_views.try_emplace(descriptor);
            if (is_new_tc) {
                if (static_cast<u32>(descriptor.format.Value()) == 0) {
                    // The format lookup only reports "format=0": name the descriptor behind it.
                    LOG_WARNING(HW_GPU,
                                "TIC {} ({}) has format 0: addr 0x{:X} {}x{}x{} type {} header {} "
                                "raw {:016X} {:016X} {:016X} {:016X}",
                                index, compute ? "compute" : "graphics", descriptor.Address(),
                                descriptor.Width(), descriptor.Height(), descriptor.Depth(),
                                static_cast<u32>(descriptor.texture_type.Value()),
                                static_cast<u32>(descriptor.header_version.Value()),
                                descriptor.raw[0], descriptor.raw[1], descriptor.raw[2],
                                descriptor.raw[3]);
                }
                pair->second = CreateImageView(descriptor);
            }
            PrepareImageView(pair->second, false, false);
            channel_state->image_view_ids.insert_or_assign(map_index, pair->second);
            return pair->second;
        }
        channel_state->image_view_ids.insert_or_assign(map_index, NULL_IMAGE_VIEW_ID);
        return NULL_IMAGE_VIEW_ID;
    }
    auto const it = channel_state->image_view_ids.find(map_index);
    if (it->second != NULL_IMAGE_VIEW_ID)
        PrepareImageView(it->second, false, false);
    return it->second;
}

template <class P>
FramebufferId TextureCache<P>::GetFramebufferId(const RenderTargets& key) {
    const auto [pair, is_new] = framebuffers.try_emplace(key);
    FramebufferId& framebuffer_id = pair->second;
    if (!is_new) {
        return framebuffer_id;
    }
    std::array<ImageView*, NUM_RT> color_buffers;
    std::ranges::transform(key.color_buffer_ids, color_buffers.begin(), [this](ImageViewId id) {
        return id ? &slot_image_views[id] : nullptr;
    });
    ImageView* const depth_buffer = key.depth_buffer_id ? &slot_image_views[key.depth_buffer_id] : nullptr;
    runtime.FlushDeferredClear();
    framebuffer_id = slot_framebuffers.insert(runtime, color_buffers, depth_buffer, key);
    return framebuffer_id;
}

template <class P>
void TextureCache<P>::WriteMemory(DAddr cpu_addr, size_t size) {
    ForEachImageInRegion(cpu_addr, size, [this, cpu_addr, size](ImageId image_id, Image& image) {
        if (True(image.flags & ImageFlagBits::CpuModified)) {
            return;
        }
        if (FullCapture::Active()) {
            FullCapture::Event("tc_cpu_write", fmt::format(
                "{{\"gpu\":{},\"image_cpu\":{},\"write_cpu\":{},\"size\":{},\"flags\":{}}}",
                image.gpu_addr, image.cpu_addr, cpu_addr, size, static_cast<u32>(image.flags)));
        }
        image.flags |= ImageFlagBits::CpuModified;
        ++binding_epoch;
        if (True(image.flags & ImageFlagBits::Tracked)) {
            UntrackImage(image, image_id);
        }
    });
}

template <class P>
bool TextureCache<P>::IsDownloadable(const ImageBase& image) const noexcept {
    if (!image.IsSafeGpuCopy()) {
        return false;
    }
    if (image.info.num_samples == 1) {
        return true;
    }
    if constexpr (P::HAS_MSAA_DOWNLOADS) {
        return runtime.CanDownloadMsaa(image.info);
    } else {
        return false;
    }
}

template <class P>
void TextureCache<P>::DownloadMemory(DAddr cpu_addr, size_t size, bool modified_only) {
    boost::container::small_vector<ImageId, 16> images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId image_id, ImageBase& image) {
        if (!IsDownloadable(image)) {
            return;
        }
        if (modified_only && (False(image.flags & ImageFlagBits::GpuModified) ||
                              True(image.flags & ImageFlagBits::CpuModified))) {
            return;
        }
        // A converted image (ASTC decoded on the host...) holds another format than the guest
        // layout: its texels do not fit the staging buffer sized for it, nor belong in guest memory.
        if (modified_only && (True(image.flags & ImageFlagBits::Converted) ||
                              IsPixelFormatASTC(image.info.format))) {
            return;
        }
        image.flags &= ~ImageFlagBits::GpuModified;
        ++binding_epoch;
        images.push_back(image_id);
    });
    if (images.empty()) {
        return;
    }
    std::ranges::sort(images, [this](ImageId lhs, ImageId rhs) {
        return slot_images[lhs].modification_tick < slot_images[rhs].modification_tick;
    });
    if constexpr (requires { runtime.ReleaseCheckpointStaging(); }) {
        if (modified_only) {
            // A Pulse capture: one readback, the size of the largest image, serves every image in
            // turn (each is finished before the next), and what the copies left behind is freed
            // after each one, so the capture holds one image's worth instead of all of them.
            u64 largest{};
            for (const ImageId image_id : images) {
                largest = (std::max)(largest, u64{slot_images[image_id].unswizzled_size_bytes});
            }
            checkpoint_downloads.images += images.size();
            checkpoint_downloads.largest = (std::max)(checkpoint_downloads.largest, largest);
            auto map = runtime.DownloadStagingBuffer(largest);
            for (const ImageId image_id : images) {
                Image& image = slot_images[image_id];
                const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
                image.DownloadMemory(map, copies);
                runtime.Finish();
                const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
                WriteBack(image, copies, map.mapped_span.first(image.unswizzled_size_bytes));
                checkpoint_downloads.pooled =
                    (std::max)(checkpoint_downloads.pooled, runtime.TransferPoolBytes());
                runtime.TrimCheckpointTransfers();
            }
            runtime.ReleaseCheckpointStaging();
            return;
        }
    }
    for (const ImageId image_id : images) {
        Image& image = slot_images[image_id];
        auto map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
        const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
        image.DownloadMemory(map, copies);
        runtime.Finish();
        const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
        WriteBack(image, copies, map.mapped_span);
        ReadbackTrace::Log("image sync", image.cpu_addr, image.unswizzled_size_bytes,
                           map.mapped_span.first(image.unswizzled_size_bytes),
                           static_cast<u32>(image.info.format), image.info.size.width,
                           image.info.size.height);
    }
}

template <class P>
void TextureCache<P>::WriteBack(const ImageBase& image, std::span<const BufferImageCopy> copies,
                                std::span<const u8> memory) {
    WriteBack(image.gpu_addr, image.cpu_addr, True(image.flags & ImageFlagBits::Sparse), image.info,
              copies, memory);
}

template <class P>
void TextureCache<P>::WriteBack(GPUVAddr gpu_addr, DAddr cpu_addr, bool sparse,
                                const ImageInfo& info, std::span<const BufferImageCopy> copies,
                                std::span<const u8> memory) {
    if (sparse) {
        SwizzleImage(*gpu_memory, gpu_addr, info, copies, memory, swizzle_data_buffer);
    } else {
        SwizzleImage(device_memory, cpu_addr, info, copies, memory, swizzle_data_buffer);
    }
}

template <class P>
Tegra::MemoryManager& TextureCache<P>::CheckpointMemoryForImage(const ImageBase& image) {
    std::scoped_lock lock{this->config_mutex};
    for (const auto& [id, space] : this->address_spaces) {
        if (space.gpu_memory->IsContinuousRange(image.gpu_addr, image.guest_size_bytes) &&
            space.gpu_memory->GpuToCpuAddress(image.gpu_addr, image.guest_size_bytes) ==
                image.cpu_addr) {
            return *space.gpu_memory;
        }
    }
    throw std::runtime_error("Pulse: authoritative texture mapping cannot be reconstructed");
}

template <class P>
void TextureCache<P>::ValidateCheckpointMemory(
    const std::function<bool(DAddr, u64)>& buffer_overlap) requires HAS_CHECKPOINT_READBACK {
    constexpr auto Unsupported = ImageFlagBits::CpuModified | ImageFlagBits::Converted |
        ImageFlagBits::Remapped | ImageFlagBits::Sparse | ImageFlagBits::BadOverlap |
        ImageFlagBits::Alias | ImageFlagBits::Rescaled | ImageFlagBits::IsDecoding;
    size_t count = 0;
    for (auto [id, image] : slot_images) {
        if (False(image->flags & ImageFlagBits::GpuModified)) continue;
        if (++count > 8192 || True(image->flags & Unsupported) || !IsDownloadable(*image) ||
            !image->aliased_images.empty() || !image->overlapping_images.empty()) {
            throw std::runtime_error("Pulse: unsupported authoritative texture state");
        }
        if (buffer_overlap && buffer_overlap(image->cpu_addr, image->guest_size_bytes)) {
            throw std::runtime_error("Pulse: authoritative texture overlaps a cached buffer");
        }
        const auto copies = FixSmallVectorADL(FullDownloadCopies(image->info));
        if (!runtime.CanCheckpointImage(*image, copies)) {
            throw std::runtime_error("Pulse: texture exceeds bounded readback support");
        }
        (void)CheckpointMemoryForImage(*image);
    }
}

template <class P>
bool TextureCache<P>::IsRegionRegisteredForCheckpoint(DAddr address, size_t size) {
    bool registered = false;
    ForEachImageInRegion(address, size, [&](ImageId, ImageBase&) { registered = true; });
    return registered;
}

template <class P>
void TextureCache<P>::DownloadCheckpointMemory() requires HAS_CHECKPOINT_READBACK {
    ValidateCheckpointMemory();
    std::vector<ImageId> dirty;
    for (auto [id, image] : slot_images) {
        if (True(image->flags & ImageFlagBits::GpuModified)) dirty.push_back(id);
    }
    std::ranges::sort(dirty, [this](ImageId a, ImageId b) {
        return slot_images[a].modification_tick < slot_images[b].modification_tick;
    });
    Common::ScratchBuffer<u8> scratch;
    for (const auto id : dirty) {
        auto& image = slot_images[id];
        const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
        const auto bytes = runtime.ReadCheckpointImage(image, copies);
        const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureCheckpoint};
        SwizzleImage(CheckpointMemoryForImage(image), image.gpu_addr, image.info, copies, bytes,
                     scratch);
        // Mark clean only after both the fence and the guest write succeeded. A failed operation
        // never publishes a partial session and does not claim this image is already preserved.
        image.flags &= ~ImageFlagBits::GpuModified;
        ++binding_epoch;
        runtime.CompleteGcDownload(image);
    }
}

template <class P>
std::optional<VideoCore::RasterizerDownloadArea> TextureCache<P>::GetFlushArea(DAddr cpu_addr,
                                                                               u64 size) {
    std::optional<VideoCore::RasterizerDownloadArea> area{};
    ForEachImageInRegion(cpu_addr, size, [&](ImageId, ImageBase& image) {
        if (False(image.flags & ImageFlagBits::GpuModified)) {
            return;
        }
        if (!area) {
            area.emplace();
            area->start_address = cpu_addr;
            area->end_address = cpu_addr + size;
            area->preemtive = true;
        }
        area->start_address = (std::min)(area->start_address, image.cpu_addr);
        area->end_address = (std::max)(area->end_address, image.cpu_addr_end);
        for (auto image_view_id : image.image_view_ids) {
            auto& image_view = slot_image_views[image_view_id];
            image_view.flags |= ImageViewFlagBits::PreemtiveDownload;
        }
        area->preemtive &= image.info.forced_flushed;
        image.info.forced_flushed = true;
    });
    return area;
}

template <class P>
void TextureCache<P>::UnmapMemory(DAddr cpu_addr, size_t size) {
    boost::container::small_vector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        Image& image = slot_images[id];
        if (True(image.flags & ImageFlagBits::Tracked)) {
            UntrackImage(image, id);
        }
        NoteImageDeleted(image, ImageDeleteReason::Unmapped);
        UnregisterImage(id);
        DeleteImage(id);
    }
}

template <class P>
void TextureCache<P>::UnmapGPUMemory(size_t as_id, GPUVAddr gpu_addr, size_t size) {
    boost::container::small_vector<ImageId, 16> deleted_images;
    ForEachImageInRegionGPU(as_id, gpu_addr, size,
                            [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        Image& image = slot_images[id];
        if (FullCapture::Active()) {
            FullCapture::Event("tc_gpu_unmap", fmt::format(
                "{{\"gpu\":{},\"unmap_gpu\":{},\"size\":{},\"flags\":{}}}", image.gpu_addr,
                gpu_addr, size, static_cast<u32>(image.flags)));
        }
        if (False(image.flags & ImageFlagBits::CpuModified)) {
            image.flags |= ImageFlagBits::CpuModified;
            ++binding_epoch;
            if (True(image.flags & ImageFlagBits::Tracked)) {
                UntrackImage(image, id);
            }
        }
        if (True(image.flags & ImageFlagBits::Remapped)) {
            continue;
        }
        image.flags |= ImageFlagBits::Remapped;
    }
}

template <class P>
bool TextureCache<P>::BlitImage(const Tegra::Engines::Fermi2D::Surface& dst,
                                const Tegra::Engines::Fermi2D::Surface& src,
                                const Tegra::Engines::Fermi2D::Config& copy) {
    const auto result = GetBlitImages(dst, src, copy);
    if (!result) {
        return false;
    }
    const BlitImages images = *result;
    const ImageId dst_id = images.dst_id;
    const ImageId src_id = images.src_id;

    PrepareImage(src_id, false, false);
    const bool discard_dst = BlitOverwritesDestination(images, src, copy);
    // What the destination was before the skipped upload, to return to if the blit draws nothing.
    const ImageFlagBits dst_flags = slot_images[dst_id].flags;
    const u64 dst_tick = slot_images[dst_id].modification_tick;
    PrepareImage(dst_id, true, discard_dst);

    Image& dst_image = slot_images[dst_id];
    Image& src_image = slot_images[src_id];
    bool is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
    bool is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);

    const bool is_resolve = src_image.info.num_samples != 1 && dst_image.info.num_samples == 1;
    if (is_src_rescaled != is_dst_rescaled) {
        if (ImageCanRescale(src_image)) {
            ScaleUp(src_image);
            is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
            if (is_resolve) {
                dst_image.info.rescaleable = true;
                for (const auto& alias : dst_image.aliased_images) {
                    Image& other_image = slot_images[alias.id];
                    other_image.info.rescaleable = true;
                }
            }
        }
        if (ImageCanRescale(dst_image)) {
            ScaleUp(dst_image);
            is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);
        }
    }
    if (is_resolve && (is_src_rescaled != is_dst_rescaled)) {
        // A resolve requires both images to be the same dimensions. Resize down if needed.
        ScaleDown(src_image);
        ScaleDown(dst_image);
        is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
        is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);
    }
    const auto& resolution = Settings::values.resolution_info;
    const auto scale_region = [&](Region2D& region) {
        region.start.x = resolution.ScaleUp(region.start.x);
        region.start.y = resolution.ScaleUp(region.start.y);
        region.end.x = resolution.ScaleUp(region.end.x);
        region.end.y = resolution.ScaleUp(region.end.y);
    };

    // TODO: Deduplicate
    const std::optional src_base = src_image.TryFindBase(src.Address());
    const SubresourceRange src_range{.base = src_base.value(), .extent = {1, 1}};
    const ImageViewInfo src_view_info(ImageViewType::e2D, images.src_format, src_range);
    const auto [src_framebuffer_id, src_view_id] = RenderTargetFromImage(src_id, src_view_info);
    const auto [src_samples_x, src_samples_y] = SamplesLog2(src_image.info.num_samples);
    Region2D src_region{
        Offset2D{.x = copy.src_x0 >> src_samples_x, .y = copy.src_y0 >> src_samples_y},
        Offset2D{.x = copy.src_x1 >> src_samples_x, .y = copy.src_y1 >> src_samples_y},
    };
    if (is_src_rescaled) {
        scale_region(src_region);
    }

    const std::optional dst_base = dst_image.TryFindBase(dst.Address());
    const SubresourceRange dst_range{.base = dst_base.value(), .extent = {1, 1}};
    const ImageViewInfo dst_view_info(ImageViewType::e2D, images.dst_format, dst_range);
    const auto [dst_framebuffer_id, dst_view_id] = RenderTargetFromImage(dst_id, dst_view_info);
    const auto [dst_samples_x, dst_samples_y] = SamplesLog2(dst_image.info.num_samples);
    Region2D dst_region{
        Offset2D{.x = copy.dst_x0 >> dst_samples_x, .y = copy.dst_y0 >> dst_samples_y},
        Offset2D{.x = copy.dst_x1 >> dst_samples_x, .y = copy.dst_y1 >> dst_samples_y},
    };
    if (is_dst_rescaled) {
        scale_region(dst_region);
    }

    // Always call this after src_framebuffer_id was queried, as the address might be invalidated.
    Framebuffer* const dst_framebuffer = &slot_framebuffers[dst_framebuffer_id];
    if constexpr (FRAMEBUFFER_BLITS) {
        // OpenGL blits from framebuffers, not images
        Framebuffer* const src_framebuffer = &slot_framebuffers[src_framebuffer_id];
        runtime.BlitFramebuffer(dst_framebuffer, src_framebuffer, dst_region, src_region,
                                copy.filter, copy.operation);
    } else {
        // Vulkan can blit images, but it lacks format reinterpretations
        // Provide a framebuffer in case it's necessary
        ImageView& dst_view = slot_image_views[dst_view_id];
        ImageView& src_view = slot_image_views[src_view_id];
        if constexpr (requires(const Image& image) {
                          runtime.BlitCanReplaceDestination(image, image, images.dst_format,
                                                            images.src_format);
                      }) {
            static_assert(std::is_same_v<decltype(runtime.BlitImage(
                                             dst_framebuffer, dst_view, src_view, dst_region,
                                             src_region, copy.filter, copy.operation)),
                                         bool>,
                          "a backend that lets blits replace their destination reports each one");
            const bool drawn = runtime.BlitImage(dst_framebuffer, dst_view, src_view, dst_region,
                                                 src_region, copy.filter, copy.operation);
            if (discard_dst && !drawn) {
                RestoreBlitDestination(dst_id, dst_flags, dst_tick);
            } else if (discard_dst && True(dst_flags & ImageFlagBits::CpuModified)) {
                VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::BlitUploadsSkipped, 1);
                VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::BlitUploadBytesSkipped,
                                             slot_images[dst_id].guest_size_bytes);
            }
        } else {
            runtime.BlitImage(dst_framebuffer, dst_view, src_view, dst_region, src_region,
                              copy.filter, copy.operation);
        }
    }
    return true;
}

template <class P>
std::pair<typename P::ImageView*, bool> TextureCache<P>::TryFindFramebufferImageView(
    const Tegra::FramebufferConfig& config, DAddr cpu_addr) {
    // TODO: Properly implement this
    const auto it = page_table.find(cpu_addr >> YUZU_PAGEBITS);
    if (it == page_table.end()) {
        return {};
    }
    const auto& image_map_ids = it->second;
    boost::container::small_vector<ImageId, 4> valid_image_ids;
    for (const ImageMapId map_id : image_map_ids) {
        const ImageMapView& map = slot_map_views[map_id];
        const ImageBase& image = slot_images[map.image_id];
        if (image.cpu_addr != cpu_addr) {
            continue;
        }
        if (image.image_view_ids.empty()) {
            continue;
        }
        valid_image_ids.push_back(map.image_id);
    }

    const auto view_format = [&]() {
        switch (config.pixel_format) {
        case Service::android::PixelFormat::Rgb565:
            return PixelFormat::R5G6B5_UNORM;
        case Service::android::PixelFormat::Bgra8888:
            return PixelFormat::B8G8R8A8_UNORM;
        default:
            return PixelFormat::A8B8G8R8_UNORM;
        }
    }();

    const auto GetImageViewForFramebuffer = [&](ImageId image_id) {
        ImageViewInfo info{ImageViewType::e2D, view_format};
        if (config.blending == Tegra::BlendMode::Opaque) {
            info.x_source = static_cast<u8>(SwizzleSource::R);
            info.y_source = static_cast<u8>(SwizzleSource::G);
            info.z_source = static_cast<u8>(SwizzleSource::B);
            info.w_source = static_cast<u8>(SwizzleSource::OneFloat);
        }
        return std::make_pair(&slot_image_views[FindOrEmplaceImageView(image_id, info)],
                              slot_images[image_id].IsRescaled());
    };

    if (valid_image_ids.size() == 1) [[likely]] {
        return GetImageViewForFramebuffer(valid_image_ids.front());
    }

    if (valid_image_ids.size() > 0) [[unlikely]] {
        auto most_recent = std::ranges::max_element(valid_image_ids, [&](auto a, auto b) {
            return slot_images[a].modification_tick < slot_images[b].modification_tick;
        });
        return GetImageViewForFramebuffer(*most_recent);
    }

    return {};
}

template <class P>
bool TextureCache<P>::HasUncommittedFlushes() const noexcept {
    return !uncommitted_downloads.empty();
}

template <class P>
bool TextureCache<P>::ShouldWaitAsyncFlushes() const noexcept {
    return !committed_downloads.empty() && !committed_downloads.front().empty();
}

template <class P>
void TextureCache<P>::CommitAsyncFlushes() {
    // This is intentionally passing the value by copy
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        auto& download_ids = uncommitted_downloads;
        if (download_ids.empty()) {
            committed_downloads.emplace_back(std::move(uncommitted_downloads));
            uncommitted_downloads.clear();
            async_buffers.emplace_back(std::move(uncommitted_async_buffers));
            uncommitted_async_buffers.clear();
            return;
        }
        size_t total_size_bytes = 0;
        size_t last_async_buffer_id = uncommitted_async_buffers.size();
        bool any_none_dma = false;
        for (PendingDownload& download_info : download_ids) {
            if (download_info.is_swizzle) {
                total_size_bytes +=
                    Common::AlignUp(slot_images[download_info.object_id].unswizzled_size_bytes, 64);
                any_none_dma = true;
                download_info.async_buffer_id = last_async_buffer_id;
            }
        }

        if (any_none_dma) {
            auto download_map = runtime.DownloadStagingBuffer(total_size_bytes, true);
            for (PendingDownload& download_info : download_ids) {
                if (download_info.is_swizzle) {
                    Image& image = slot_images[download_info.object_id];
                    download_info.gpu_addr = image.gpu_addr;
                    download_info.cpu_addr = image.cpu_addr;
                    download_info.info = image.info;
                    download_info.size = image.unswizzled_size_bytes;
                    download_info.sparse = True(image.flags & ImageFlagBits::Sparse);
                    const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
                    image.DownloadMemory(download_map, copies);
                    download_map.offset += Common::AlignUp(image.unswizzled_size_bytes, 64);
                }
            }
            uncommitted_async_buffers.emplace_back(download_map);
        }

        async_buffers.emplace_back(std::move(uncommitted_async_buffers));
        uncommitted_async_buffers.clear();
    }
    committed_downloads.emplace_back(std::move(uncommitted_downloads));
    uncommitted_downloads.clear();
}

template <class P>
void TextureCache<P>::PopAsyncFlushes() {
    if (committed_downloads.empty()) {
        return;
    }
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        const auto& download_ids = committed_downloads.front();
        if (download_ids.empty()) {
            committed_downloads.pop_front();
            async_buffers.pop_front();
            return;
        }
        auto download_map = std::move(async_buffers.front());
        for (size_t i = download_ids.size(); i > 0; i--) {
            auto& download_info = download_ids[i - 1];
            auto& download_buffer = download_map[download_info.async_buffer_id];
            if (download_info.is_swizzle) {
                const auto copies = FixSmallVectorADL(FullDownloadCopies(download_info.info));
                download_buffer.offset -= Common::AlignUp(download_info.size, 64);
                std::span<u8> download_span =
                    download_buffer.mapped_span.subspan(download_buffer.offset);
                const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
                WriteBack(download_info.gpu_addr, download_info.cpu_addr, download_info.sparse,
                          download_info.info, copies, download_span);
                ReadbackTrace::Log("image async", download_info.cpu_addr, download_info.size,
                                   download_span.first((std::min<size_t>)(download_span.size(),
                                                                          download_info.size)),
                                   static_cast<u32>(download_info.info.format),
                                   download_info.info.size.width, download_info.info.size.height);
            } else {
                const BufferDownload& buffer_info = slot_buffer_downloads[download_info.object_id];
                std::span<u8> download_span =
                    download_buffer.mapped_span.subspan(download_buffer.offset);
                const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
                gpu_memory->WriteBlockUnsafe(buffer_info.address, download_span.data(),
                                             buffer_info.size);
                ReadbackTrace::Log("image->buffer async", buffer_info.address, buffer_info.size,
                                   download_span.first((std::min<size_t>)(download_span.size(),
                                                                          buffer_info.size)));
                slot_buffer_downloads.erase(download_info.object_id);
            }
        }
        for (auto& download_buffer : download_map) {
            async_buffers_death_ring.emplace_back(download_buffer);
        }
        committed_downloads.pop_front();
        async_buffers.pop_front();
    } else {
        const auto& download_ids = committed_downloads.front();
        if (download_ids.empty()) {
            committed_downloads.pop_front();
            return;
        }
        size_t total_size_bytes = 0;
        for (const PendingDownload& download_info : download_ids) {
            if (download_info.is_swizzle) {
                total_size_bytes += slot_images[download_info.object_id].unswizzled_size_bytes;
            }
        }
        auto download_map = runtime.DownloadStagingBuffer(total_size_bytes);
        const size_t original_offset = download_map.offset;
        for (const PendingDownload& download_info : download_ids) {
            if (!download_info.is_swizzle) {
                continue;
            }
            Image& image = slot_images[download_info.object_id];
            const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
            image.DownloadMemory(download_map, copies);
            download_map.offset += image.unswizzled_size_bytes;
        }
        // Wait for downloads to finish
        runtime.Finish();
        download_map.offset = original_offset;
        std::span<u8> download_span = download_map.mapped_span;
        for (const PendingDownload& download_info : download_ids) {
            if (!download_info.is_swizzle) {
                continue;
            }
            const ImageBase& image = slot_images[download_info.object_id];
            const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
            const VideoCommon::GeoHunt::WriterScope geo_writer{VideoCommon::GeoHunt::Writer::TextureDownload};
            WriteBack(image, copies, download_span);
            download_map.offset += image.unswizzled_size_bytes;
            download_span = download_span.subspan(image.unswizzled_size_bytes);
        }
        committed_downloads.pop_front();
    }
}

template <class P>
ImageId TextureCache<P>::DmaImageId(const Tegra::DMA::ImageOperand& operand, bool is_upload) {
    const ImageInfo dst_info(operand);
    const ImageId dst_id = FindDMAImage(dst_info, operand.address);
    if (!dst_id) {
        return NULL_IMAGE_ID;
    }
    auto& image = slot_images[dst_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        // No need to waste time on an image that's synced with guest
        return NULL_IMAGE_ID;
    }
    if (image.info.type == ImageType::e3D) {
        // Don't accelerate 3D images.
        return NULL_IMAGE_ID;
    }
    if (!is_upload && !image.info.dma_downloaded) {
        // Force a full sync.
        image.info.dma_downloaded = true;
        return NULL_IMAGE_ID;
    }
    const auto base = image.TryFindBase(operand.address);
    if (!base) {
        return NULL_IMAGE_ID;
    }
    return dst_id;
}

template <class P>
bool TextureCache<P>::IsRescaling() const noexcept {
    return is_rescaling;
}

template <class P>
bool TextureCache<P>::IsRescaling(const ImageViewBase& image_view) const noexcept {
    if (image_view.type == ImageViewType::Buffer) {
        return false;
    }
    const ImageBase& image = slot_images[image_view.image_id];
    return True(image.flags & ImageFlagBits::Rescaled);
}

template <class P>
bool TextureCache<P>::IsRegionGpuModified(DAddr addr, size_t size) {
    bool is_modified = false;
    ForEachImageInRegion(addr, size, [&is_modified](ImageId, ImageBase& image) {
        if (False(image.flags & ImageFlagBits::GpuModified)) {
            return false;
        }
        is_modified = true;
        return true;
    });
    return is_modified;
}

template <class P>
std::pair<typename TextureCache<P>::Image*, BufferImageCopy> TextureCache<P>::DmaBufferImageCopy(
    const Tegra::DMA::ImageCopy& copy_info, const Tegra::DMA::BufferOperand& buffer_operand,
    const Tegra::DMA::ImageOperand& image_operand, ImageId image_id, bool modifies_image) {
    const auto [level, base] = PrepareDmaImage(image_id, image_operand.address, modifies_image);
    auto* image = &slot_images[image_id];
    const u32 buffer_size = static_cast<u32>(buffer_operand.pitch * buffer_operand.height);
    const u32 bpp = VideoCore::Surface::BytesPerBlock(image->info.format);
    const auto convert = [old_bpp = image_operand.bytes_per_pixel, bpp](u32 value) {
        return (old_bpp * value) / bpp;
    };
    const u32 base_x = convert(image_operand.params.origin.x.Value());
    const u32 base_y = image_operand.params.origin.y.Value();
    const u32 length_x = convert(copy_info.length_x);
    const u32 length_y = copy_info.length_y;

    const BufferImageCopy copy{
        .buffer_offset = 0,
        .buffer_size = buffer_size,
        .buffer_row_length = convert(buffer_operand.pitch),
        .buffer_image_height = buffer_operand.height,
        .image_subresource =
            {
                .base_level = static_cast<s32>(level),
                .base_layer = static_cast<s32>(base),
                .num_layers = 1,
            },
        .image_offset =
            {
                .x = static_cast<s32>(base_x),
                .y = static_cast<s32>(base_y),
                .z = 0,
            },
        .image_extent =
            {
                .width = length_x,
                .height = length_y,
                .depth = 1,
            },
    };
    return {image, copy};
}

template <class P>
void TextureCache<P>::DownloadImageIntoBuffer(typename TextureCache<P>::Image* image,
                                              typename TextureCache<P>::BufferType buffer,
                                              size_t buffer_offset,
                                              std::span<const VideoCommon::BufferImageCopy> copies,
                                              GPUVAddr address, size_t size) {
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        const BufferDownload new_buffer_download{address, size};
        auto slot = slot_buffer_downloads.insert(new_buffer_download);
        const PendingDownload new_download{false, uncommitted_async_buffers.size(), slot};
        uncommitted_downloads.emplace_back(new_download);
        auto download_map = runtime.DownloadStagingBuffer(size, true);
        uncommitted_async_buffers.emplace_back(download_map);
        std::array buffers{
            buffer,
            download_map.buffer,
        };
        std::array<size_t, 2> buffer_offsets{
            buffer_offset,
            download_map.offset,
        };
        image->DownloadMemory(buffers, buffer_offsets, copies);
    } else {
        image->DownloadMemory(buffer, buffer_offset, copies);
    }
}

template <class P>
void TextureCache<P>::RefreshContents(Image& image, ImageId image_id) {
    VideoCore::Perf::ScopedNsTimer refresh_timer{VideoCore::Perf::Counter::TextureCacheRefreshNs};
    if (False(image.flags & ImageFlagBits::CpuModified)) {
        // Only upload modified images
        return;
    }

    const VideoCore::FrameTrace::ScopedSpan trace_upload{
        VideoCore::FrameTrace::Event::TextureUploadLong, image.gpu_addr};
    VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureUploadInfo,
                                image.guest_size_bytes, image.gpu_addr);
    VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureUploadFormat,
                                static_cast<u64>(image.info.format), image.gpu_addr);
    if (FullCapture::Active()) {
        // A refresh replaces the whole image with guest memory, GPU-written texels included.
        FullCapture::Event("tc_refresh", fmt::format(
            "{{\"gpu\":{},\"cpu\":{},\"size\":{},\"layers\":{},\"levels\":{},\"format\":{},"
            "\"flags\":{}}}",
            image.gpu_addr, image.cpu_addr, image.guest_size_bytes, image.info.resources.layers,
            image.info.resources.levels, static_cast<u32>(image.info.format),
            static_cast<u32>(image.flags)));
    }
    image.flags &= ~ImageFlagBits::CpuModified;
    image.load_tick = modification_tick;

    TrackImage(image, image_id);

    if (image.info.num_samples > 1 && !runtime.CanUploadMSAA()) {
        // Logged once: it repeats for every upload of every MSAA image.
        static std::atomic<bool> logged{};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(HW_GPU, "MSAA image uploads are not implemented");
        }
        runtime.TransitionImageLayout(image);
        return;
    }
    if (True(image.flags & ImageFlagBits::AsynchronousDecode)) {
        QueueAsyncDecode(image, image_id);
        return;
    }

    const bool gpu_unswizzle_enabled = Settings::values.gpu_unswizzle_enabled.GetValue();

    if (gpu_unswizzle_enabled &&
        IsPixelFormatBCn(image.info.format) &&
        image.info.type == ImageType::e3D &&
        image.info.resources.levels == 1 &&
        image.info.resources.layers == 1 &&
        MapSizeBytes(image) >= gpu_unswizzle_maxsize &&
        False(image.flags & ImageFlagBits::GpuModified)) {

        QueueAsyncUnswizzle(image, image_id);
        return;
    }
    VideoCore::Perf::LapTimer timer;
    auto staging = [&] {
        const VideoCore::FrameTrace::ScopedSpan span{
            VideoCore::FrameTrace::Event::TextureUploadStaging, image.gpu_addr};
        size_t size = MapSizeBytes(image);
        if constexpr (requires { runtime.UploadRowLayout(); }) {
            if (False(image.flags & (ImageFlagBits::AcceleratedUpload | ImageFlagBits::Converted))) {
                size = CalculateHostUnswizzledSizeBytes(image.info, runtime.UploadRowLayout());
            }
        }
        return runtime.UploadStagingBuffer(size);
    }();
    timer.Lap(VideoCore::Perf::Counter::TextureCacheStagingNs);
    UploadImageContents(image, staging);
    runtime.InsertUploadMemoryBarrier();
}

template <class P>
template <typename StagingBuffer>
void TextureCache<P>::UploadImageContents(Image& image, StagingBuffer& staging) {
    const std::span<u8> mapped_span = staging.mapped_span;
    const GPUVAddr gpu_addr = image.gpu_addr;

    if (True(image.flags & ImageFlagBits::AcceleratedUpload)) {
        VideoCore::Perf::LapTimer timer;
        VideoCore::FrameTrace::ScopedSpan trace_read{
            VideoCore::FrameTrace::Event::TextureUploadRead, gpu_addr};
        gpu_memory->ReadBlock(gpu_addr, mapped_span.data(), mapped_span.size_bytes(),
                              VideoCommon::CacheType::NoTextureCache);
        trace_read.Finish();
        timer.Lap(VideoCore::Perf::Counter::TextureCacheUnswizzleNs);
        const auto uploads = FullUploadSwizzles(image.info);
        VideoCore::FrameTrace::ScopedSpan trace_backend{
            VideoCore::FrameTrace::Event::TextureUploadBackend, gpu_addr};
        runtime.AccelerateImageUpload(image, staging, FixSmallVectorADL(uploads), 0, 0);
        timer.Lap(VideoCore::Perf::Counter::TextureCacheBackendUploadNs);
        return;
    }

    VideoCore::Perf::LapTimer timer;
    VideoCore::FrameTrace::ScopedSpan trace_read{
        VideoCore::FrameTrace::Event::TextureUploadRead, gpu_addr};
    Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead> swizzle_data(
        *gpu_memory, gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);
    trace_read.Finish();
    if (True(image.flags & ImageFlagBits::Converted)) {
        VideoCore::FrameTrace::ScopedSpan trace_unswizzle{
            VideoCore::FrameTrace::Event::TextureUploadUnswizzle, gpu_addr};
        unswizzle_data_buffer.resize_destructive(image.unswizzled_size_bytes);
        auto copies = FixSmallVectorADL(UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, unswizzle_data_buffer));
        trace_unswizzle.Finish();
        if constexpr (requires { image.PreserveGuestBlocks(unswizzle_data_buffer, copies); }) {
            image.PreserveGuestBlocks(unswizzle_data_buffer, copies);
        }
        {
            const VideoCore::FrameTrace::ScopedSpan trace_convert{
                VideoCore::FrameTrace::Event::TextureUploadConvert, gpu_addr};
            VideoCore::Perf::ScopedTimer decode_timer{
                VideoCore::Perf::Counter::TextureDecodeUs};
            ConvertImage(unswizzle_data_buffer, image.info, mapped_span, copies);
        }
        timer.Lap(VideoCore::Perf::Counter::TextureCacheUnswizzleNs);
        const VideoCore::FrameTrace::ScopedSpan trace_backend{
            VideoCore::FrameTrace::Event::TextureUploadBackend, gpu_addr};
        image.UploadMemory(staging, copies);
    } else {
        VideoCore::FrameTrace::ScopedSpan trace_unswizzle{
            VideoCore::FrameTrace::Event::TextureUploadUnswizzle, gpu_addr};
        // Straight into the backend's copy footprint when it has one (staging sized to match in
        // UploadImage), so the backend copies the rows as they are.
        HostRowLayout host_layout{};
        if constexpr (requires { runtime.UploadRowLayout(); }) {
            host_layout = runtime.UploadRowLayout();
        }
        const auto copies = FixSmallVectorADL(UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, mapped_span, host_layout));
        trace_unswizzle.Finish();
        timer.Lap(VideoCore::Perf::Counter::TextureCacheUnswizzleNs);
        const VideoCore::FrameTrace::ScopedSpan trace_backend{
            VideoCore::FrameTrace::Event::TextureUploadBackend, gpu_addr};
        image.UploadMemory(staging, copies);
    }
    timer.Lap(VideoCore::Perf::Counter::TextureCacheBackendUploadNs);
}

template <class P>
ImageViewId TextureCache<P>::CreateImageView(const TICEntry& config) {
    const ImageInfo info(config);
    if (info.type == ImageType::Buffer) {
        const ImageViewInfo view_info(config, 0);
        return slot_image_views.insert(runtime, info, view_info, config.Address());
    }
    const u32 layer_offset = config.BaseLayer() * info.layer_stride;
    const GPUVAddr image_gpu_addr = config.Address() - layer_offset;
    const ImageId image_id = FindOrInsertImage(info, image_gpu_addr);
    if (!image_id) {
        return NULL_IMAGE_VIEW_ID;
    }
    ImageBase& image = slot_images[image_id];
    const SubresourceBase base = image.TryFindBase(config.Address()).value();
    ASSERT(base.level == 0);
    const ImageViewInfo view_info(config, base.layer);
    const ImageViewId image_view_id = FindOrEmplaceImageView(image_id, view_info);
    ImageViewBase& image_view = slot_image_views[image_view_id];
    image_view.flags |= ImageViewFlagBits::Strong;
    image.flags |= ImageFlagBits::Strong;
    return image_view_id;
}

template <class P>
ImageId TextureCache<P>::FindOrInsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                           RelaxedOptions options) {
    if (const ImageId image_id = FindImage(info, gpu_addr, options); image_id) {
        return image_id;
    }
    return InsertImage(info, gpu_addr, options);
}

template <class P>
ImageId TextureCache<P>::FindImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                   RelaxedOptions options) {
    VideoCore::Perf::ScopedNsTimer timer{VideoCore::Perf::Counter::TextureCacheFindNs};
    VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::TextureCacheFinds, 1);
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, CalculateGuestSizeInBytes(info));
        if (!cpu_addr) {
            return ImageId{};
        }
    }
    const bool broken_views =
        runtime.HasBrokenTextureViewFormats() || True(options & RelaxedOptions::ForceBrokenViews);
    const bool native_bgr = runtime.HasNativeBgr();
    const bool flexible_formats = True(options & RelaxedOptions::Format);
    ImageId image_id{};
    boost::container::small_vector<ImageId, 8> image_ids;
    const auto lambda = [&](ImageId existing_image_id, ImageBase& existing_image) {
        if (True(existing_image.flags & ImageFlagBits::Remapped)) {
            return false;
        }
        if (info.type == ImageType::Linear || existing_image.info.type == ImageType::Linear)
            [[unlikely]] {
            const bool strict_size = False(options & RelaxedOptions::Size) &&
                                     True(existing_image.flags & ImageFlagBits::Strong);
            const ImageInfo& existing = existing_image.info;
            if (existing_image.gpu_addr == gpu_addr && existing.type == info.type &&
                existing.pitch == info.pitch &&
                IsPitchLinearSameSize(existing, info, strict_size) &&
                IsViewCompatible(existing.format, info.format, broken_views, native_bgr)) {
                image_id = existing_image_id;
                image_ids.push_back(existing_image_id);
                return !flexible_formats && existing.format == info.format;
            }
        } else if (IsSubresource(info, existing_image, gpu_addr, options, broken_views,
                                 native_bgr)) {
            image_id = existing_image_id;
            image_ids.push_back(existing_image_id);
            return !flexible_formats && existing_image.info.format == info.format;
        }
        return false;
    };
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info), lambda);
    if (image_ids.size() <= 1) [[likely]] {
        return image_id;
    }
    auto image_ids_compare = [this](ImageId a, ImageId b) {
        auto& image_a = slot_images[a];
        auto& image_b = slot_images[b];
        return image_a.modification_tick < image_b.modification_tick;
    };
    return *std::ranges::max_element(image_ids, image_ids_compare);
}

template <class P>
bool TextureCache<P>::ImageCanRescale(ImageBase& image) {
    if (!image.info.rescaleable) {
        return false;
    }
    if (Settings::values.resolution_info.downscale && !image.info.downscaleable) {
        return false;
    }
    if (True(image.flags & (ImageFlagBits::Rescaled | ImageFlagBits::CheckingRescalable))) {
        return true;
    }
    if (True(image.flags & ImageFlagBits::IsRescalable)) {
        return true;
    }
    image.flags |= ImageFlagBits::CheckingRescalable;
    for (const auto& alias : image.aliased_images) {
        Image& other_image = slot_images[alias.id];
        if (!ImageCanRescale(other_image)) {
            image.flags &= ~ImageFlagBits::CheckingRescalable;
            return false;
        }
    }
    image.flags &= ~ImageFlagBits::CheckingRescalable;
    image.flags |= ImageFlagBits::IsRescalable;
    return true;
}

template <class P>
void TextureCache<P>::InvalidateScale(Image& image) {
    ++binding_epoch;
    if (image.scale_tick <= frame_tick) {
        image.scale_tick = frame_tick + 1;
    }
    ReleaseImageViews(image);
}

template <class P>
void TextureCache<P>::ReleaseImageViews(Image& image) {
    const std::span<const ImageViewId> image_view_ids = image.image_view_ids;
    auto& dirty = maxwell3d->dirty.flags;
    dirty[Dirty::RenderTargets] = true;
    dirty[Dirty::ZetaBuffer] = true;
    for (size_t rt = 0; rt < NUM_RT; ++rt) {
        dirty[Dirty::ColorBuffer0 + rt] = true;
    }
    for (const ImageViewId image_view_id : image_view_ids) {
        std::ranges::replace(render_targets.color_buffer_ids, image_view_id, ImageViewId{});
        if (render_targets.depth_buffer_id == image_view_id) {
            render_targets.depth_buffer_id = ImageViewId{};
        }
    }
    RemoveImageViewReferences(image_view_ids);
    RemoveFramebuffers(image_view_ids);
    for (const ImageViewId image_view_id : image_view_ids) {
        sentenced_image_view.Push(std::move(slot_image_views[image_view_id]));
        slot_image_views.erase(image_view_id);
    }
    image.image_view_ids.clear();
    image.image_view_infos.clear();
    for (size_t c : active_channel_ids) {
        auto& channel_info = channel_storage[c];

        if constexpr (ENABLE_VALIDATION)
            for (auto& e : channel_info.image_view_ids)
                e.second = CORRUPT_ID;
        channel_info.graphics_image_table.Invalidate();
        channel_info.compute_image_table.Invalidate();
    }
    has_deleted_images = true;
    ++binding_epoch;
}

template <class P>
u64 TextureCache<P>::GetScaledImageSizeBytes(const ImageBase& image) {
    const u64 scale_up = static_cast<u64>(Settings::values.resolution_info.up_scale *
                                          Settings::values.resolution_info.up_scale);
    const u64 down_shift = static_cast<u64>(Settings::values.resolution_info.down_shift +
                                            Settings::values.resolution_info.down_shift);
    const u64 image_size_bytes =
        static_cast<u64>((std::max)(image.guest_size_bytes, image.unswizzled_size_bytes));
    const u64 tentative_size = (image_size_bytes * scale_up) >> down_shift;
    const u64 fitted_size = Common::AlignUp(tentative_size, 1024);
    return fitted_size;
}

template <class P>
void TextureCache<P>::QueueAsyncDecode(Image& image, ImageId image_id) {
    UNIMPLEMENTED_IF(False(image.flags & ImageFlagBits::Converted));
    LOG_INFO(HW_GPU, "Queuing async texture decode");

    image.flags |= ImageFlagBits::IsDecoding;
    auto decode = std::make_unique<AsyncDecodeContext>();
    auto* decode_ptr = decode.get();
    decode->image_id = image_id;
    async_decodes.push_back(std::move(decode));

    std::vector<u8> local_unswizzle_data_buffer(image.unswizzled_size_bytes, 0);
    Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead> swizzle_data(*gpu_memory, image.gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);
    auto copies = UnswizzleImage(*gpu_memory, image.gpu_addr, image.info, swizzle_data, local_unswizzle_data_buffer);
    if constexpr (requires { image.PreserveGuestBlocks(local_unswizzle_data_buffer, copies); }) {
        image.PreserveGuestBlocks(local_unswizzle_data_buffer, copies);
    }
    const size_t out_size = MapSizeBytes(image);

    auto func = [out_size, copies, info = image.info,
                 input = std::move(local_unswizzle_data_buffer),
                 async_decode = decode_ptr]() mutable {
        async_decode->decoded_data.resize_destructive(out_size);
        std::span copies_span{copies.data(), copies.size()};
        ConvertImage(input, info, async_decode->decoded_data, copies_span);

        // TODO: Do we need this lock?
        std::unique_lock lock{async_decode->mutex};
        async_decode->copies = std::move(copies);
        async_decode->complete = true;
    };
    texture_decode_worker.QueueWork(std::move(func));
}

template <class P>
void TextureCache<P>::QueueAsyncUnswizzle(Image& image, ImageId image_id) {
    if (True(image.flags & ImageFlagBits::IsDecoding)) {
        return;
    }

    image.flags |= ImageFlagBits::IsDecoding;

    unswizzle_queue.push_back({
        .image_id = image_id,
        .info = image.info
    });
}

template <class P>
void TextureCache<P>::TickAsyncDecode() {
    bool has_uploads{};
    auto i = async_decodes.begin();
    while (i != async_decodes.end()) {
        auto* async_decode = i->get();
        std::unique_lock lock{async_decode->mutex};
        if (!async_decode->complete) {
            ++i;
            continue;
        }
        Image& image = slot_images[async_decode->image_id];
        auto staging = runtime.UploadStagingBuffer(MapSizeBytes(image));
        std::memcpy(staging.mapped_span.data(), async_decode->decoded_data.data(),
                    async_decode->decoded_data.size());
        image.UploadMemory(staging, FixSmallVectorADL(async_decode->copies));
        image.flags &= ~ImageFlagBits::IsDecoding;
        has_uploads = true;
        i = async_decodes.erase(i);
    }
    if (has_uploads) {
        runtime.InsertUploadMemoryBarrier();
    }
}

template <class P>
void TextureCache<P>::TickAsyncUnswizzle() {
    if (unswizzle_queue.empty()) {
        return;
    }

    if(current_unswizzle_frame > 0) {
        current_unswizzle_frame--;
        return;
    }

    PendingUnswizzle& task = unswizzle_queue.front();
    Image& image = slot_images[task.image_id];

    if (!task.initialized) {
        task.total_size = MapSizeBytes(image);
        task.staging_buffer = runtime.UploadStagingBuffer(task.total_size, true);

        const auto& info = image.info;
        const u32 bytes_per_block = BytesPerBlock(info.format);
        const u32 width_blocks = Common::DivCeil(info.size.width, 4u);
        const u32 height_blocks = Common::DivCeil(info.size.height, 4u);

        const u32 stride = width_blocks * bytes_per_block;
        const u32 aligned_height = height_blocks;
        task.bytes_per_slice = static_cast<size_t>(stride) * aligned_height;
        task.last_submitted_offset = 0;
        task.initialized = true;
    }

    // Read data
    if (task.current_offset < task.total_size) {
        const size_t remaining = task.total_size - task.current_offset;

        size_t copy_amount = (std::min)(swizzle_chunk_size, remaining);

        if (remaining > swizzle_chunk_size) {
            copy_amount = (copy_amount / task.bytes_per_slice) * task.bytes_per_slice;
            if (copy_amount == 0) copy_amount = task.bytes_per_slice;
        }

        gpu_memory->ReadBlock(image.gpu_addr + task.current_offset,
                              task.staging_buffer.mapped_span.data() + task.current_offset,
                              copy_amount);
        task.current_offset += copy_amount;
    }

    const bool is_final_batch = task.current_offset >= task.total_size;
    const size_t bytes_ready = task.current_offset - task.last_submitted_offset;
    const u32 complete_slices = static_cast<u32>(bytes_ready / task.bytes_per_slice);

    if (complete_slices >= swizzle_slices_per_batch || (is_final_batch && complete_slices > 0)) {
        const u32 z_start = static_cast<u32>(task.last_submitted_offset / task.bytes_per_slice);
        const u32 slices_to_process = (std::min)(complete_slices, swizzle_slices_per_batch);
        const u32 z_count = (std::min)(slices_to_process, image.info.size.depth - z_start);

        if (z_count > 0) {
            const auto uploads = FullUploadSwizzles(task.info);
            runtime.AccelerateImageUpload(image, task.staging_buffer, FixSmallVectorADL(uploads), z_start, z_count);
            task.last_submitted_offset += (static_cast<size_t>(z_count) * task.bytes_per_slice);
        }
    }

    // Check if complete
    const u32 slices_submitted = static_cast<u32>(task.last_submitted_offset / task.bytes_per_slice);
    const bool all_slices_submitted = slices_submitted >= image.info.size.depth;

    if (is_final_batch && all_slices_submitted) {
        runtime.FreeDeferredStagingBuffer(task.staging_buffer);
        image.flags &= ~ImageFlagBits::IsDecoding;
        unswizzle_queue.pop_front();

        // Wait 4 frames to process the next entry
        current_unswizzle_frame = 4u;
    }
}

template <class P>
bool TextureCache<P>::ScaleUp(Image& image) {
    const bool has_copy = image.HasScaled();
    const bool rescaled = image.ScaleUp();
    if (!has_copy && image.HasScaled()) {
        total_used_memory += GetScaledImageSizeBytes(image);
    }
    if (!rescaled) {
        return false;
    }
    InvalidateScale(image);
    return true;
}

template <class P>
bool TextureCache<P>::ScaleDown(Image& image) {
    const bool rescaled = image.ScaleDown();
    if (!rescaled) {
        return false;
    }
    InvalidateScale(image);
    return true;
}

template <class P>
ImageId TextureCache<P>::InsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                     RelaxedOptions options) {
    VideoCore::Perf::ScopedNsTimer timer{VideoCore::Perf::Counter::TextureCacheInsertNs};
    VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::TextureCacheInserts, 1);
    if (!IsCreatableImage(info, gpu_addr)) {
        return ImageId{};
    }
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        const auto size = CalculateGuestSizeInBytes(info);
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, size);
        if (!cpu_addr) {
            const DAddr fake_addr = ~(1ULL << 40ULL) + virtual_invalid_space;
            virtual_invalid_space += Common::AlignUp(size, 32);
            cpu_addr = std::optional<DAddr>(fake_addr);
        }
    }
    ASSERT_MSG(cpu_addr, "Tried to insert an image to an invalid gpu_addr={:#x}", gpu_addr);
    const ImageId image_id = JoinImages(info, gpu_addr, *cpu_addr);
    const Image& image = slot_images[image_id];
    // Using "image.gpu_addr" instead of "gpu_addr" is important because it might be different
    const auto [it, is_new] = image_allocs_table.try_emplace(image.gpu_addr);
    if (is_new) {
        it->second = slot_image_allocs.insert();
    }
    slot_image_allocs[it->second].images.push_back(image_id);
    return image_id;
}

template <class P>
bool TextureCache<P>::IsCreatableImage(const ImageInfo& info, GPUVAddr gpu_addr) {
    const auto [samples_x, samples_y] = SamplesLog2(static_cast<int>(info.num_samples));
    const ImageExtentRequest request{
        .is_3d = info.type == ImageType::e3D,
        .width = info.size.width >> samples_x,
        .height = info.size.height >> samples_y,
        .depth = info.size.depth,
        .layers = static_cast<u32>(info.resources.layers),
        .levels = static_cast<u32>(info.resources.levels),
    };
    if (FitsImageLimits(request)) {
        return true;
    }
    // Checked before anything sizes the image: garbage dimensions overflow the guest size math.
    // A texture header or render target read from garbage. Creating it could only fail in the
    // host allocator, which stops the GPU; without an image the draw samples the null texture
    // or skips the target, like a header the guest never wrote.
    static std::atomic<u32> rejected{};
    const u32 count = rejected.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8 || count % 1024 == 0) {
        LOG_WARNING(HW_GPU,
                    "Skipping impossible image #{} at {:#x}: {} type {} {}x{}x{} layers {} "
                    "levels {} samples {}",
                    count, gpu_addr, info.format, static_cast<u32>(info.type), info.size.width,
                    info.size.height, info.size.depth, info.resources.layers,
                    info.resources.levels, info.num_samples);
    }
    return false;
}

template <class P>
bool TextureCache<P>::IsResizedImage(const ImageBase& new_image, const ImageBase& old) const {
    // Not when the old size was used this frame: a pass alternating two sizes would then copy
    // and re-create on every draw.
    if (!ReclaimSupersededImages() || old.gpu_addr != new_image.gpu_addr ||
        lru_cache.Tick(old.lru_index) >= frame_tick) {
        return false;
    }
    const ImageInfo& a = old.info;
    const ImageInfo& b = new_image.info;
    return a.type == ImageType::e2D && b.type == ImageType::e2D && a.format == b.format &&
           a.num_samples == b.num_samples && a.resources.levels == 1 &&
           b.resources.levels == 1 && a.resources.layers == 1 && b.resources.layers == 1 &&
           a.size != b.size && old.aliased_images.size() == 1 && old.overlapping_images.empty() &&
           False(old.flags & (ImageFlagBits::Sparse | ImageFlagBits::Remapped));
}

template <class P>
bool TextureCache<P>::IsSupersededOverlap(const ImageBase& old) const {
    // The GC evicts these BadOverlap images without a download. Two frames unused keeps the ones
    // a frame still samples or renders to.
    return ReclaimSupersededImages() && old.info.resources.levels == 1 &&
           old.info.block.depth == 0 && lru_cache.Tick(old.lru_index) + 2 <= frame_tick &&
           False(old.flags & (ImageFlagBits::Sparse | ImageFlagBits::Remapped |
                              ImageFlagBits::IsDecoding | ImageFlagBits::CostlyLoad));
}

template <class P>
ImageId TextureCache<P>::JoinImages(const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr) {
    VideoCore::Perf::LapTimer phase_timer;
    ImageInfo new_info = info;
    const size_t size_bytes = CalculateGuestSizeInBytes(new_info);
    const bool broken_views = runtime.HasBrokenTextureViewFormats();
    const bool native_bgr = runtime.HasNativeBgr();
    join_overlap_ids.clear();
    join_overlaps_found.clear();
    join_left_aliased_ids.clear();
    join_right_aliased_ids.clear();
    join_ignore_textures.clear();
    join_bad_overlap_ids.clear();
    join_copies_to_do.clear();
    join_alias_indices.clear();
    const bool this_is_linear = info.type == ImageType::Linear;
    const auto region_check = [&](ImageId overlap_id, ImageBase& overlap) {
        if (True(overlap.flags & ImageFlagBits::Remapped)) {
            join_ignore_textures.insert(overlap_id);
            return;
        }
        const bool overlap_is_linear = overlap.info.type == ImageType::Linear;
        if (this_is_linear != overlap_is_linear) {
            return;
        }
        if (this_is_linear && overlap_is_linear) {
            if (info.pitch == overlap.info.pitch && gpu_addr == overlap.gpu_addr) {
                // Alias linear images with the same pitch
                join_left_aliased_ids.push_back(overlap_id);
            }
            return;
        }
        join_overlaps_found.insert(overlap_id);
        constexpr bool strict_size = true;
        const std::optional<OverlapResult> solution = ResolveOverlap(
            new_info, gpu_addr, cpu_addr, overlap, strict_size, broken_views, native_bgr);
        if (solution) {
            gpu_addr = solution->gpu_addr;
            cpu_addr = solution->cpu_addr;
            new_info.resources = solution->resources;
            join_overlap_ids.push_back(overlap_id);
            join_copies_to_do.emplace_back(JoinCopy{false, overlap_id});
            return;
        }
        const auto options = AliasOptions(new_info, overlap.info);
        const ImageBase new_image_base(new_info, gpu_addr, cpu_addr);
        if (IsSubresource(new_info, overlap, gpu_addr, options, broken_views, native_bgr)) {
            join_left_aliased_ids.push_back(overlap_id);
            overlap.flags |= ImageFlagBits::Alias;
            join_copies_to_do.emplace_back(JoinCopy{true, overlap_id});
        } else if (IsSubresource(overlap.info, new_image_base, overlap.gpu_addr, options,
                                 broken_views, native_bgr)) {
            join_right_aliased_ids.push_back(overlap_id);
            overlap.flags |= ImageFlagBits::Alias;
            join_copies_to_do.emplace_back(JoinCopy{true, overlap_id});
        } else {
            join_bad_overlap_ids.push_back(overlap_id);
        }
    };
    ForEachImageInRegion(cpu_addr, size_bytes, region_check);
    const auto region_check_gpu = [&](ImageId overlap_id, ImageBase& overlap) {
        if (!join_overlaps_found.contains(overlap_id)) {
            if (True(overlap.flags & ImageFlagBits::Remapped)) {
                join_ignore_textures.insert(overlap_id);
            }
            if (overlap.gpu_addr == gpu_addr && overlap.guest_size_bytes == size_bytes) {
                join_ignore_textures.insert(overlap_id);
            }
        }
    };
    ForEachSparseImageInRegion(channel_state->gpu_memory.GetID(), gpu_addr, size_bytes,
                               region_check_gpu);
    phase_timer.Lap(VideoCore::Perf::Counter::TextureCacheOverlapNs);
    diag_join[0] += join_overlaps_found.empty() && join_ignore_textures.empty();
    diag_join[1] += join_overlap_ids.size();
    diag_join[2] += join_left_aliased_ids.size();
    diag_join[3] += join_right_aliased_ids.size();
    diag_join[4] += join_bad_overlap_ids.size();
    diag_join[5] += join_ignore_textures.size();

    bool can_rescale = info.rescaleable;
    bool any_rescaled = false;
    for (const auto& copy : join_copies_to_do) {
        if (!can_rescale) {
            break;
        }
        Image& sibling = slot_images[copy.id];
        can_rescale &= ImageCanRescale(sibling);
        any_rescaled |= True(sibling.flags & ImageFlagBits::Rescaled);
    }

    can_rescale &= any_rescaled;

    if (can_rescale) {
        for (const auto& copy : join_copies_to_do) {
            Image& sibling = slot_images[copy.id];
            ScaleUp(sibling);
        }
    } else {
        for (const auto& copy : join_copies_to_do) {
            Image& sibling = slot_images[copy.id];
            ScaleDown(sibling);
        }
    }

    if (WantsOpaqueAstcScan(new_info)) {
        // The format is fixed now: ASTC without alpha becomes BC1, half of BC3.
        Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead> blocks(
            *gpu_memory, gpu_addr, CalculateGuestSizeInBytes(new_info), &swizzle_data_buffer);
        DetectOpaqueAstc(new_info, std::span<const u8>{blocks.data(), blocks.size()});
    }
    const ImageId new_image_id = slot_images.insert(runtime, new_info, gpu_addr, cpu_addr);
    phase_timer.Lap(VideoCore::Perf::Counter::TextureCacheImageCreateNs);
    Image& new_image = slot_images[new_image_id];
    VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureCreate,
                                new_image.gpu_addr, new_image.guest_size_bytes);

    new_image.allocation_tick = frame_tick;
    NoteImageCreated(new_image);
    if (const auto evicted = gc_evicted_at.find(new_image.gpu_addr); evicted != gc_evicted_at.end()) {
        if (frame_tick <= evicted->second + GC_RELOAD_WINDOW) {
            ++diag_reload[0];
            diag_reload[1] += new_image.guest_size_bytes;
        }
        gc_evicted_at.erase(evicted);
    }

    if (!gpu_memory->IsContinuousRange(new_image.gpu_addr, new_image.guest_size_bytes) &&
        new_info.is_sparse) {
        new_image.flags |= ImageFlagBits::Sparse;
    }

    for (const ImageId overlap_id : join_ignore_textures) {
        Image& overlap = slot_images[overlap_id];
        if (True(overlap.flags & ImageFlagBits::GpuModified)) [[unlikely]] {
            // The GPU-written contents of an ignored overlap are lost; note it, keep running.
            static std::atomic<u32> reported{0};
            if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(HW_GPU, "Texture cache: dropped a GPU-written image of type {} on join",
                            static_cast<int>(overlap.info.type));
            }
        }
        if (True(overlap.flags & ImageFlagBits::Tracked)) {
            UntrackImage(overlap, overlap_id);
        }
        NoteImageDeleted(overlap, ImageDeleteReason::JoinDropped);
        UnregisterImage(overlap_id);
        DeleteImage(overlap_id);
    }

    const ImageId predecessor = RenderTargetInheritance()
                                    ? FindPreviousSize(new_info, new_image.gpu_addr)
                                    : ImageId{};
    if (predecessor) {
        // The same render target at another size (dynamic resolution), drawn to or sampled: its
        // contents live only on the GPU, so the guest memory is stale. Copy them from the previous
        // size instead of uploading it, and delete that size and the older ones so each target
        // keeps one image.
        const auto superseded = [this](ImageId id) {
            return std::find(join_superseded_ids.begin(), join_superseded_ids.end(), id) !=
                   join_superseded_ids.end();
        };
        const auto drop = [&superseded](auto& ids) {
            ids.erase(std::remove_if(ids.begin(), ids.end(), superseded), ids.end());
        };
        drop(join_bad_overlap_ids);
        drop(join_left_aliased_ids);
        drop(join_right_aliased_ids);
        join_copies_to_do.erase(std::remove_if(join_copies_to_do.begin(), join_copies_to_do.end(),
                                               [&superseded](const JoinCopy& copy) {
                                                   return superseded(copy.id);
                                               }),
                                join_copies_to_do.end());
        Image& previous = slot_images[predecessor];
        new_image.flags &= ~ImageFlagBits::CpuModified;
        TrackImage(new_image, new_image_id);
        const SubresourceLayers layers{.num_layers = new_info.resources.layers};
        const ImageCopy copy{
            .src_subresource = layers,
            .dst_subresource = layers,
            .src_offset = {},
            .dst_offset = {},
            .extent = {(std::min)(previous.info.size.width, new_info.size.width),
                       (std::min)(previous.info.size.height, new_info.size.height), 1},
        };
        runtime.CopyImage(new_image, previous, std::span<const ImageCopy>{&copy, 1});
        new_image.flags |= ImageFlagBits::GpuModified;
        VideoCommon::GpuWrittenPages::Mark(new_image.cpu_addr, new_image.cpu_addr_end - new_image.cpu_addr);
        new_image.modification_tick = previous.modification_tick;
        for (const ImageId stale_id : join_superseded_ids) {
            Image& stale = slot_images[stale_id];
            if (True(stale.flags & ImageFlagBits::Tracked)) {
                UntrackImage(stale, stale_id);
            }
            NoteImageDeleted(stale, ImageDeleteReason::Superseded);
            UnregisterImage(stale_id);
            DeleteImage(stale_id);
        }
        if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
            ++churn_inherited;
        }
    } else {
        // TODO: Only upload what we need
        RefreshContents(new_image, new_image_id);
    }
    if (RenderTargetInheritance()) {
        RetireStaleSizes(new_image);
    }

    if (can_rescale) {
        ScaleUp(new_image);
    } else {
        ScaleDown(new_image);
    }

    std::ranges::sort(join_copies_to_do, [this](const JoinCopy& lhs, const JoinCopy& rhs) {
        const ImageBase& lhs_image = slot_images[lhs.id];
        const ImageBase& rhs_image = slot_images[rhs.id];
        return lhs_image.modification_tick < rhs_image.modification_tick;
    });

    ImageBase& new_image_base = new_image;
    for (const ImageId aliased_id : join_right_aliased_ids) {
        ImageBase& aliased = slot_images[aliased_id];
        size_t alias_index = new_image_base.aliased_images.size();
        if (!AddImageAlias(new_image_base, aliased, new_image_id, aliased_id)) {
            continue;
        }
        join_alias_indices.emplace(aliased_id, alias_index);
        new_image.flags |= ImageFlagBits::Alias;
    }
    for (const ImageId aliased_id : join_left_aliased_ids) {
        ImageBase& aliased = slot_images[aliased_id];
        size_t alias_index = new_image_base.aliased_images.size();
        if (!AddImageAlias(aliased, new_image_base, aliased_id, new_image_id)) {
            continue;
        }
        join_alias_indices.emplace(aliased_id, alias_index);
        new_image.flags |= ImageFlagBits::Alias;
    }
    for (const ImageId aliased_id : join_bad_overlap_ids) {
        ImageBase& aliased = slot_images[aliased_id];
        aliased.overlapping_images.push_back(new_image_id);
        new_image.overlapping_images.push_back(aliased_id);
        if (aliased.info.resources.levels == 1 && aliased.info.block.depth == 0 &&
            aliased.overlapping_images.size() > 1) {
            aliased.flags |= ImageFlagBits::BadOverlap;
        }
        if (new_image.info.resources.levels == 1 && new_image.info.block.depth == 0 &&
            new_image.overlapping_images.size() > 1) {
            new_image.flags |= ImageFlagBits::BadOverlap;
        }
    }
    join_bad_overlap_ids.erase(
        std::remove_if(join_bad_overlap_ids.begin(), join_bad_overlap_ids.end(),
                       [&](ImageId overlap_id) {
                           Image& overlap = slot_images[overlap_id];
                           if (!IsSupersededOverlap(overlap)) {
                               return false;
                           }
                           if (True(overlap.flags & ImageFlagBits::Tracked)) {
                               UntrackImage(overlap, overlap_id);
                           }
                           UnregisterImage(overlap_id);
                           DeleteImage(overlap_id);
                           ++reclaimed_overlaps;
                           return true;
                       }),
        join_bad_overlap_ids.end());

    for (const auto& copy_object : join_copies_to_do) {
        Image& overlap = slot_images[copy_object.id];
        if (copy_object.is_alias) {
            if (!overlap.IsSafeGpuCopy()) {
                continue;
            }
            const auto alias_pointer = join_alias_indices.find(copy_object.id);
            if (alias_pointer == join_alias_indices.end()) {
                continue;
            }
            const AliasedImage& aliased = new_image.aliased_images[alias_pointer->second];
            CopyImage(new_image_id, aliased.id, aliased.copies);
            new_image.modification_tick = overlap.modification_tick;
            if (IsResizedImage(new_image, overlap)) {
                if (True(overlap.flags & ImageFlagBits::Tracked)) {
                    UntrackImage(overlap, copy_object.id);
                }
                UnregisterImage(copy_object.id);
                DeleteImage(copy_object.id);
                ++replaced_resized_images;
            }
            continue;
        }
        // A 3D image can only take its slices from a single-level 3D image. Anything else gives
        // copy regions outside the destination, and the Series GPU hangs on them
        // (DXGI_ERROR_DEVICE_HUNG a few seconds later). Losing those contents is the lesser harm.
        const bool copyable_into_3d =
            new_info.type != ImageType::e3D ||
            (overlap.info.type == ImageType::e3D && overlap.info.resources.levels == 1);
        if (!copyable_into_3d && True(overlap.flags & ImageFlagBits::GpuModified)) [[unlikely]] {
            static std::atomic<u32> reported{0};
            if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(HW_GPU,
                            "Texture cache: dropped a join copy into a 3D image from type {} with "
                            "{} levels",
                            static_cast<int>(overlap.info.type), overlap.info.resources.levels);
            }
        }
        if (copyable_into_3d && True(overlap.flags & ImageFlagBits::GpuModified)) {
            new_image.flags |= ImageFlagBits::GpuModified;
            VideoCommon::GpuWrittenPages::Mark(new_image.cpu_addr, new_image.cpu_addr_end - new_image.cpu_addr);
            const auto& resolution = Settings::values.resolution_info;
            const SubresourceBase base = new_image.TryFindBase(overlap.gpu_addr).value();
            const u32 up_scale = can_rescale ? resolution.up_scale : 1;
            const u32 down_shift = can_rescale ? resolution.down_shift : 0;
            auto copies = MakeShrinkImageCopies(new_info, overlap.info, base, up_scale, down_shift);
            if (overlap.info.num_samples != new_image.info.num_samples) {
                runtime.CopyImageMSAA(new_image, overlap, FixSmallVectorADL(copies));
            } else {
                runtime.CopyImage(new_image, overlap, FixSmallVectorADL(copies));
            }
            new_image.modification_tick = overlap.modification_tick;
        }
        if (True(overlap.flags & ImageFlagBits::Tracked)) {
            UntrackImage(overlap, copy_object.id);
        }
        NoteImageDeleted(overlap, ImageDeleteReason::JoinMerged);
        UnregisterImage(copy_object.id);
        DeleteImage(copy_object.id);
    }

    if (AliasCapture::Wants(new_image)) {
        const auto ids = [this](std::span<const ImageId> list) {
            std::string out = "[";
            for (const ImageId id : list) {
                fmt::format_to(std::back_inserter(out), "{}{}", out.size() > 1 ? "," : "",
                               AliasCapture::Describe(slot_images[id]));
            }
            return out + "]";
        };
        FullCapture::Event("tc_join",
            fmt::format("{{\"image\":{},\"aliases\":{},\"resolved\":{},\"left\":{},\"right\":{},"
                        "\"bad\":{},\"ignored\":{}}}",
                        AliasCapture::Describe(new_image), new_image.aliased_images.size(),
                        join_overlap_ids.size(), ids(join_left_aliased_ids),
                        ids(join_right_aliased_ids), ids(join_bad_overlap_ids),
                        join_ignore_textures.size()));
    }
    {
        VideoCore::Perf::ScopedNsTimer timer{
            VideoCore::Perf::Counter::TextureCacheRegisterNs};
        RegisterImage(new_image_id);
    }
    return new_image_id;
}

template <class P>
void TextureCache<P>::RetireStaleSizes(const Image& new_image) {
    // An older size at this address without GPU contents only mirrors guest memory. Dynamic
    // resolution leaves one behind each time a sampled render target changes size, faster than
    // the GC evicts them, so they are deleted here instead of being linked as bad overlaps.
    join_superseded_ids.clear();
    for (const ImageId id : join_bad_overlap_ids) {
        const Image& overlap = slot_images[id];
        if (overlap.gpu_addr == new_image.gpu_addr && overlap.info.format == new_image.info.format &&
            False(overlap.flags & ImageFlagBits::GpuModified) && !UsedSinceLastFrame(overlap)) {
            join_superseded_ids.push_back(id);
        }
    }
    if (join_superseded_ids.empty()) {
        return;
    }
    join_bad_overlap_ids.erase(
        std::remove_if(join_bad_overlap_ids.begin(), join_bad_overlap_ids.end(),
                       [this](ImageId id) {
                           return std::find(join_superseded_ids.begin(), join_superseded_ids.end(),
                                            id) != join_superseded_ids.end();
                       }),
        join_bad_overlap_ids.end());
    for (const ImageId stale_id : join_superseded_ids) {
        Image& stale = slot_images[stale_id];
        if (True(stale.flags & ImageFlagBits::Tracked)) {
            UntrackImage(stale, stale_id);
        }
        NoteImageDeleted(stale, ImageDeleteReason::Superseded);
        UnregisterImage(stale_id);
        DeleteImage(stale_id);
    }
}

template <class P>
ImageId TextureCache<P>::FindPreviousSize(const ImageInfo& info, GPUVAddr gpu_addr) {
    const auto fallback = [this](InheritFallback reason) {
        if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
            ++churn_inherit_fallbacks[static_cast<size_t>(reason)];
        }
        return ImageId{};
    };
    if (join_bad_overlap_ids.empty() && join_left_aliased_ids.empty() &&
        join_right_aliased_ids.empty()) {
        return fallback(InheritFallback::NewAddress);
    }
    if (info.type != ImageType::e2D || info.resources.levels != 1 || info.num_samples != 1 ||
        !join_overlap_ids.empty()) {
        return fallback(InheritFallback::Layout);
    }
    // The newest GPU contents in the range decide. When they belong to a previous size of this
    // target, the guest memory is stale and that size is copied instead. Overlaps without GPU
    // contents only mirror guest memory (or older data) and hold nothing to keep.
    const auto same_target = [&](const Image& overlap) {
        const ImageInfo& existing = overlap.info;
        return overlap.gpu_addr == gpu_addr && existing.format == info.format &&
               existing.type == info.type && existing.num_samples == info.num_samples &&
               existing.resources.levels == 1 &&
               existing.resources.layers == info.resources.layers;
    };
    join_superseded_ids.clear();
    ImageId predecessor{};
    const auto visit = [&](std::span<const ImageId> ids) {
        for (const ImageId id : ids) {
            const Image& overlap = slot_images[id];
            if (same_target(overlap)) {
                join_superseded_ids.push_back(id);
            }
            if (False(overlap.flags & ImageFlagBits::GpuModified)) {
                continue;
            }
            if (!predecessor ||
                overlap.modification_tick > slot_images[predecessor].modification_tick) {
                predecessor = id;
            }
        }
    };
    visit(join_bad_overlap_ids);
    visit(join_left_aliased_ids);
    visit(join_right_aliased_ids);
    if (!predecessor) {
        return fallback(InheritFallback::NoPredecessor);
    }
    const Image& previous = slot_images[predecessor];
    if (!same_target(previous)) {
        return fallback(InheritFallback::NewerOverlap);
    }
    if (True(previous.flags & ImageFlagBits::CpuModified)) {
        return fallback(InheritFallback::CpuData);
    }
    // Games reuse one address for a dynamic size and a fixed one within a frame. Sizes used this
    // frame or the previous one stay, or the fixed size would be recreated on every frame; the
    // predecessor is still copied, since the guest memory holds nothing newer.
    join_superseded_ids.erase(
        std::remove_if(join_superseded_ids.begin(), join_superseded_ids.end(),
                       [this](ImageId id) { return UsedSinceLastFrame(slot_images[id]); }),
        join_superseded_ids.end());
    return predecessor;
}

template <class P>
bool TextureCache<P>::BlitOverwritesDestination(const BlitImages& images,
                                                const Tegra::Engines::Fermi2D::Surface& src,
                                                const Tegra::Engines::Fermi2D::Config& copy) {
    if constexpr (requires(const Image& image) {
                      runtime.BlitCanReplaceDestination(image, image, images.dst_format,
                                                        images.src_format);
                  }) {
        if (images.dst_id == images.src_id) {
            return false;
        }
        const Image& dst_image = slot_images[images.dst_id];
        const Image& src_image = slot_images[images.src_id];
        // One plain subresource with nothing aliasing it: the blit rectangle is all there is.
        // Equal scales keep BlitImage from rescaling, so the rectangle reaches the backend as is.
        if (dst_image.info.type != ImageType::e2D || dst_image.info.resources.levels != 1 ||
            dst_image.info.resources.layers != 1 || !dst_image.aliased_images.empty() ||
            True(dst_image.flags & ImageFlagBits::Rescaled) !=
                True(src_image.flags & ImageFlagBits::Rescaled)) {
            return false;
        }
        const std::optional src_base = src_image.TryFindBase(src.Address());
        if (!src_base) {
            return false;
        }
        const u32 src_width = (std::max)(1U, src_image.info.size.width >> src_base->level);
        const u32 src_height = (std::max)(1U, src_image.info.size.height >> src_base->level);
        const BlitRect src_rect{copy.src_x0, copy.src_y0, copy.src_x1, copy.src_y1};
        const BlitRect dst_rect{copy.dst_x0, copy.dst_y0, copy.dst_x1, copy.dst_y1};
        return BlitRewritesTarget(src_rect, dst_rect, src_width, src_height,
                                  dst_image.info.size.width, dst_image.info.size.height) &&
               runtime.BlitCanReplaceDestination(dst_image, src_image, images.dst_format,
                                                 images.src_format);
    } else {
        return false;
    }
}

template <class P>
void TextureCache<P>::RestoreBlitDestination(ImageId image_id, ImageFlagBits flags, u64 tick) {
    // The backend drew nothing, so guest memory still holds what the skipped upload would have
    // sent: put back the modified state and the page tracking that goes with it.
    Image& image = slot_images[image_id];
    if (False(flags & ImageFlagBits::Tracked) && True(image.flags & ImageFlagBits::Tracked)) {
        UntrackImage(image, image_id);
    }
    constexpr ImageFlagBits contents = ImageFlagBits::CpuModified | ImageFlagBits::GpuModified;
    image.flags = (image.flags & ~contents) | (flags & contents);
    if (True(flags & ImageFlagBits::GpuModified)) {
        VideoCommon::GpuWrittenPages::Mark(image.cpu_addr, image.cpu_addr_end - image.cpu_addr);
    }
    image.modification_tick = tick;
    ++binding_epoch;
    VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::BlitDiscardsRestored, 1);
}

template <class P>
std::optional<typename TextureCache<P>::BlitImages> TextureCache<P>::GetBlitImages(
    const Tegra::Engines::Fermi2D::Surface& dst, const Tegra::Engines::Fermi2D::Surface& src,
    const Tegra::Engines::Fermi2D::Config& copy) {

    constexpr auto FIND_OPTIONS = RelaxedOptions::Samples;
    const GPUVAddr dst_addr = dst.Address();
    const GPUVAddr src_addr = src.Address();
    ImageInfo dst_info(dst);
    ImageInfo src_info(src);
    const bool can_be_depth_blit =
        dst_info.format == src_info.format && copy.filter == Tegra::Engines::Fermi2D::Filter::Point;
    ImageId dst_id;
    ImageId src_id;
    RelaxedOptions try_options = FIND_OPTIONS;
    if (can_be_depth_blit) {
        try_options |= RelaxedOptions::Format;
    }
    do {
        has_deleted_images = false;
        src_id = FindImage(src_info, src_addr, try_options);
        dst_id = FindImage(dst_info, dst_addr, try_options);
        if (!copy.must_accelerate) {
            do {
                if (!src_id && !dst_id) {
                    return std::nullopt;
                }
                if (src_id && True(slot_images[src_id].flags & ImageFlagBits::GpuModified)) {
                    break;
                }
                if (dst_id && True(slot_images[dst_id].flags & ImageFlagBits::GpuModified)) {
                    break;
                }
                return std::nullopt;
            } while (false);
        }
        const ImageBase* const src_image = src_id ? &slot_images[src_id] : nullptr;
        if (src_image && src_image->info.num_samples > 1) {
            // The 2D engine has no depth or integer formats, so these copies name the same bits
            // by a color format. An image of that format would replace the multisampled one and
            // lose its contents.
            if (can_be_depth_blit) {
                const ImageBase* const dst_image = dst_id ? &slot_images[dst_id] : nullptr;
                DeduceBlitImages(dst_info, src_info, dst_image, src_image);
            }
            const PixelFormat src_format = src_image->info.format;
            if (dst_info.format == src_info.format &&
                VideoCore::Surface::IsPixelFormatInteger(src_format) &&
                !VideoCore::Surface::IsPixelFormatInteger(src_info.format) &&
                VideoCore::Surface::BytesPerBlock(src_format) ==
                    VideoCore::Surface::BytesPerBlock(src_info.format)) {
                src_info.format = src_format;
                dst_info.format = src_format;
            }
            RelaxedOptions find_options{FIND_OPTIONS | RelaxedOptions::ForceBrokenViews};
            src_id = FindOrInsertImage(src_info, src_addr, find_options);
            dst_id = FindOrInsertImage(dst_info, dst_addr, find_options);
            if (has_deleted_images) {
                continue;
            }
            break;
        }
        if (can_be_depth_blit) {
            const ImageBase* const dst_image = dst_id ? &slot_images[dst_id] : nullptr;
            DeduceBlitImages(dst_info, src_info, dst_image, src_image);
            if (GetFormatType(dst_info.format) != GetFormatType(src_info.format)) {
                continue;
            }
        }
        if (!src_id) {
            src_id = InsertImage(src_info, src_addr, RelaxedOptions{});
        }
        if (!dst_id) {
            dst_id = InsertImage(dst_info, dst_addr, RelaxedOptions{});
        }
    } while (has_deleted_images);
    if (!src_id || !dst_id) {
        // One side is an impossible image (IsCreatableImage); there is nothing to blit.
        return std::nullopt;
    }
    const ImageBase& src_image = slot_images[src_id];
    const ImageBase& dst_image = slot_images[dst_id];
    const bool native_bgr = runtime.HasNativeBgr();
    if (GetFormatType(dst_info.format) != GetFormatType(dst_image.info.format) ||
        GetFormatType(src_info.format) != GetFormatType(src_image.info.format) ||
        !VideoCore::Surface::IsViewCompatible(dst_info.format, dst_image.info.format, false,
                                              native_bgr) ||
        !VideoCore::Surface::IsViewCompatible(src_info.format, src_image.info.format, false,
                                              native_bgr)) {
        // Make sure the images match the expected format.
        do {
            has_deleted_images = false;
            src_id = FindOrInsertImage(src_info, src_addr, RelaxedOptions{});
            dst_id = FindOrInsertImage(dst_info, dst_addr, RelaxedOptions{});
        } while (has_deleted_images);
        if (!src_id || !dst_id) {
            return std::nullopt;
        }
    }
    return {BlitImages{
        .dst_id = dst_id,
        .src_id = src_id,
        .dst_format = dst_info.format,
        .src_format = src_info.format,
    }};
}

template <class P>
ImageId TextureCache<P>::FindDMAImage(const ImageInfo& info, GPUVAddr gpu_addr) {
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, CalculateGuestSizeInBytes(info));
        if (!cpu_addr) {
            return ImageId{};
        }
    }
    ImageId image_id{};
    boost::container::small_vector<ImageId, 8> image_ids;
    const auto lambda = [&](ImageId existing_image_id, ImageBase& existing_image) {
        if (True(existing_image.flags & ImageFlagBits::Remapped)) {
            return false;
        }
        if (info.type == ImageType::Linear || existing_image.info.type == ImageType::Linear)
            [[unlikely]] {
            const bool strict_size = True(existing_image.flags & ImageFlagBits::Strong);
            const ImageInfo& existing = existing_image.info;
            if (existing_image.gpu_addr == gpu_addr && existing.type == info.type &&
                existing.pitch == info.pitch &&
                IsPitchLinearSameSize(existing, info, strict_size) &&
                IsViewCompatible(existing.format, info.format, false, true)) {
                image_id = existing_image_id;
                image_ids.push_back(existing_image_id);
                return true;
            }
        } else if (IsSubCopy(info, existing_image, gpu_addr)) {
            image_id = existing_image_id;
            image_ids.push_back(existing_image_id);
            return true;
        }
        return false;
    };
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info), lambda);
    if (image_ids.size() <= 1) [[likely]] {
        return image_id;
    }
    auto image_ids_compare = [this](ImageId a, ImageId b) {
        auto& image_a = slot_images[a];
        auto& image_b = slot_images[b];
        return image_a.modification_tick < image_b.modification_tick;
    };
    return *std::ranges::max_element(image_ids, image_ids_compare);
}

template <class P>
std::pair<u32, u32> TextureCache<P>::PrepareDmaImage(ImageId dst_id, GPUVAddr base_addr,
                                                     bool mark_as_modified) {
    const auto& image = slot_images[dst_id];
    const auto base = image.TryFindBase(base_addr);
    PrepareImage(dst_id, mark_as_modified, false);
    const auto& new_image = slot_images[dst_id];
    lru_cache.Touch(new_image.lru_index, frame_tick);
    return std::make_pair(base->level, base->layer);
}

template <class P>
SamplerId TextureCache<P>::FindSampler(const TSCEntry& config, bool compute) {
    if (std::ranges::all_of(config.raw, [](u64 value) { return value == 0; })) {
        return NULL_SAMPLER_ID;
    }
    const auto [pair, is_new] = channel_state->samplers.try_emplace(config);
    if (is_new) {
        pair->second = slot_samplers.insert(runtime, config);
    }
    return pair->second;
}

template <class P>
ImageViewId TextureCache<P>::FindColorBuffer(size_t index) {
    const auto& regs = maxwell3d->regs;
    if (index >= regs.rt_control.count) {
        return ImageViewId{};
    }
    const auto& rt = regs.rt[index];
    const GPUVAddr gpu_addr = rt.Address();
    if (gpu_addr == 0) {
        return ImageViewId{};
    }
    if (rt.format == Tegra::RenderTargetFormat::NONE) {
        return ImageViewId{};
    }
    const ImageInfo info(regs.rt[index], regs.anti_alias_samples_mode);
    return FindRenderTargetView(info, gpu_addr);
}

template <class P>
ImageViewId TextureCache<P>::FindDepthBuffer() {
    const auto& regs = maxwell3d->regs;
    if (!regs.zeta_enable) {
        return ImageViewId{};
    }
    const GPUVAddr gpu_addr = regs.zeta.Address();
    if (gpu_addr == 0) {
        return ImageViewId{};
    }
    const ImageInfo info(regs.zeta, regs.zeta_size, regs.anti_alias_samples_mode);
    if (MipRenderTargets()) {
        if (const ImageViewId view_id = FindMipRenderTargetView(info, gpu_addr)) {
            return view_id;
        }
    }
    return FindRenderTargetView(info, gpu_addr);
}

template <class P>
ImageViewId TextureCache<P>::FindMipRenderTargetView(const ImageInfo& info, GPUVAddr gpu_addr) {
    // Depth pyramids are rendered level by level, each target at its level's offset with a
    // width rounded up to the pitch, so only the relaxed size matches. A separate image there
    // reaches the pyramid only through alias copies; rendering into the level is what the
    // hardware does.
    if (info.type == ImageType::Linear) {
        return ImageViewId{};
    }
    const std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        return ImageViewId{};
    }
    const bool broken_views = runtime.HasBrokenTextureViewFormats();
    const bool native_bgr = runtime.HasNativeBgr();
    ImageId image_id{};
    SubresourceBase base{};
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info),
                         [&](ImageId existing_id, ImageBase& existing) {
                             if (True(existing.flags & ImageFlagBits::Remapped) ||
                                 existing.info.type == ImageType::Linear ||
                                 existing.info.resources.levels < 2 ||
                                 existing.info.format != info.format) {
                                 return false;
                             }
                             const std::optional<SubresourceBase> found =
                                 FindSubresource(info, existing, gpu_addr, RelaxedOptions::Size,
                                                 broken_views, native_bgr);
                             if (!found || found->level == 0) {
                                 return false;
                             }
                             image_id = existing_id;
                             base = *found;
                             return true;
                         });
    if (!image_id) {
        return ImageViewId{};
    }
    const SubresourceRange range{
        .base = base,
        .extent = {.levels = 1, .layers = info.resources.layers},
    };
    return FindOrEmplaceImageView(image_id,
                                  ImageViewInfo(RenderTargetImageViewType(info), info.format, range));
}

template <class P>
ImageViewId TextureCache<P>::FindRenderTargetView(const ImageInfo& info, GPUVAddr gpu_addr) {
    ImageId image_id{};
    bool delete_state = has_deleted_images;
    do {
        has_deleted_images = false;
        image_id = FindOrInsertImage(info, gpu_addr);
        delete_state |= has_deleted_images;
    } while (has_deleted_images);
    has_deleted_images = delete_state;
    if (!image_id) {
        return NULL_IMAGE_VIEW_ID;
    }
    Image& image = slot_images[image_id];
    const ImageViewType view_type = RenderTargetImageViewType(info);
    SubresourceBase base;
    if (image.info.type == ImageType::Linear) {
        base = SubresourceBase{.level = 0, .layer = 0};
    } else {
        base = image.TryFindBase(gpu_addr).value();
    }
    const s32 layers = image.info.type == ImageType::e3D ? info.size.depth : info.resources.layers;
    const SubresourceRange range{
        .base = base,
        .extent = {.levels = 1, .layers = layers},
    };
    return FindOrEmplaceImageView(image_id, ImageViewInfo(view_type, info.format, range));
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInRegion(DAddr cpu_addr, size_t size, Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 32> images;
    boost::container::small_vector<ImageMapId, 32> maps;
    ForEachCPUPage(cpu_addr, size, [this, &images, &maps, cpu_addr, size, func](u64 page) {
        const auto it = page_table.find(page);
        if (it == page_table.end()) {
            if constexpr (BOOL_BREAK) {
                return false;
            } else {
                return;
            }
        }
        for (const ImageMapId map_id : it->second) {
            ImageMapView& map = slot_map_views[map_id];
            if (map.picked) {
                continue;
            }
            if (!map.Overlaps(cpu_addr, size)) {
                continue;
            }
            map.picked = true;
            maps.push_back(map_id);
            Image& image = slot_images[map.image_id];
            if (True(image.flags & ImageFlagBits::Picked)) {
                continue;
            }
            image.flags |= ImageFlagBits::Picked;
            images.push_back(map.image_id);
            if constexpr (BOOL_BREAK) {
                if (func(map.image_id, image)) {
                    return true;
                }
            } else {
                func(map.image_id, image);
            }
        }
        if constexpr (BOOL_BREAK) {
            return false;
        }
    });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
    for (const ImageMapId map_id : maps) {
        slot_map_views[map_id].picked = false;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInRegionGPU(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                              Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 8> images;
    auto storage_id = getStorageID(as_id);
    if (!storage_id) {
        return;
    }
    auto& gpu_page_table = gpu_page_table_storage[*storage_id * 2];
    ForEachGPUPage(gpu_addr, size,
                   [this, &gpu_page_table, &images, gpu_addr, size, func](u64 page) {
                       const auto it = gpu_page_table.find(page);
                       if (it == gpu_page_table.end()) {
                           if constexpr (BOOL_BREAK) {
                               return false;
                           } else {
                               return;
                           }
                       }
                       for (const ImageId image_id : it->second) {
                           Image& image = slot_images[image_id];
                           if (True(image.flags & ImageFlagBits::Picked)) {
                               continue;
                           }
                           if (!image.OverlapsGPU(gpu_addr, size)) {
                               continue;
                           }
                           image.flags |= ImageFlagBits::Picked;
                           images.push_back(image_id);
                           if constexpr (BOOL_BREAK) {
                               if (func(image_id, image)) {
                                   return true;
                               }
                           } else {
                               func(image_id, image);
                           }
                       }
                       if constexpr (BOOL_BREAK) {
                           return false;
                       }
                   });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachSparseImageInRegion(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                                 Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 8> images;
    auto storage_id = getStorageID(as_id);
    if (!storage_id) {
        return;
    }
    auto& sparse_page_table = gpu_page_table_storage[*storage_id * 2 + 1];
    ForEachGPUPage(gpu_addr, size,
                   [this, &sparse_page_table, &images, gpu_addr, size, func](u64 page) {
                       const auto it = sparse_page_table.find(page);
                       if (it == sparse_page_table.end()) {
                           if constexpr (BOOL_BREAK) {
                               return false;
                           } else {
                               return;
                           }
                       }
                       for (const ImageId image_id : it->second) {
                           Image& image = slot_images[image_id];
                           if (True(image.flags & ImageFlagBits::Picked)) {
                               continue;
                           }
                           if (!image.OverlapsGPU(gpu_addr, size)) {
                               continue;
                           }
                           image.flags |= ImageFlagBits::Picked;
                           images.push_back(image_id);
                           if constexpr (BOOL_BREAK) {
                               if (func(image_id, image)) {
                                   return true;
                               }
                           } else {
                               func(image_id, image);
                           }
                       }
                       if constexpr (BOOL_BREAK) {
                           return false;
                       }
                   });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachSparseSegment(ImageBase& image, Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, GPUVAddr, DAddr, size_t>::type;
    constexpr bool RETURNS_BOOL = std::is_same_v<FuncReturn, bool>;
    const auto segments = gpu_memory->GetSubmappedRange(image.gpu_addr, image.guest_size_bytes);
    for (const auto& [gpu_addr, size] : segments) {
        std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        ASSERT(cpu_addr);
        if constexpr (RETURNS_BOOL) {
            if (func(gpu_addr, *cpu_addr, size)) {
                break;
            }
        } else {
            func(gpu_addr, *cpu_addr, size);
        }
    }
}

template <class P>
ImageViewId TextureCache<P>::FindOrEmplaceImageView(ImageId image_id, const ImageViewInfo& info) {
    Image& image = slot_images[image_id];
    if (const ImageViewId image_view_id = image.FindView(info); image_view_id) {
        return image_view_id;
    }
    VideoCore::Perf::ScopedNsTimer timer{VideoCore::Perf::Counter::TextureCacheViewCreateNs};
    VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::TextureCacheViewsCreated, 1);
    const bool grows = slot_image_views.full();
    if (grows) {
        VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::TextureCacheViewSlotGrows, 1);
    }
    ImageViewId image_view_id;
    {
        VideoCore::Perf::ScopedNsTimer insert_timer{
            grows ? VideoCore::Perf::Counter::TextureCacheViewSlotGrowNs
                  : VideoCore::Perf::Counter::TextureCacheViewSlotInsertNs};
        if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
            Common::SlotInsertProfile profile;
            image_view_id = slot_image_views.insert_profiled(profile, runtime, info, image_id, image,
                                                             slot_images);
            VideoCore::Perf::Add(VideoCore::Perf::Counter::TextureCacheViewSlotClockNs,
                                 profile.clock_ns);
            VideoCore::Perf::Add(VideoCore::Perf::Counter::TextureCacheViewSlotFreeNs,
                                 profile.free_index_ns);
            VideoCore::Perf::Add(VideoCore::Perf::Counter::TextureCacheViewSlotConstructNs,
                                 profile.construct_ns);
            VideoCore::Perf::Add(VideoCore::Perf::Counter::TextureCacheViewSlotBitNs,
                                 profile.storage_bit_ns);
        } else {
            image_view_id = slot_image_views.insert(runtime, info, image_id, image, slot_images);
        }
    }
    {
        VideoCore::Perf::ScopedNsTimer index_timer{
            VideoCore::Perf::Counter::TextureCacheViewIndexNs};
        image.InsertView(info, image_view_id);
    }
    return image_view_id;
}

template <class P>
void TextureCache<P>::RegisterImage(ImageId image_id) {
    ImageBase& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    // New overlaps (aliases) and views.
    ++binding_epoch;
    u64 tentative_size = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
    if ((IsPixelFormatASTC(image.info.format) &&
         True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
        True(image.flags & ImageFlagBits::Converted)) {
        // What the host image holds: per image, since ASTC arrays may skip recompression.
        tentative_size = image.converted_size_bytes;
    }
    total_used_memory += Common::AlignUp(tentative_size, 1024);
    image.lru_index = lru_cache.Insert(image_id, frame_tick);
    image.channel = channel_state->gpu_page_table_index;

    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, image_id](u64 page) {
        (*channel_state->gpu_page_table)[page].push_back(image_id);
    });
    if (False(image.flags & ImageFlagBits::Sparse)) {
        auto map_id =
            slot_map_views.insert(image.gpu_addr, image.cpu_addr, image.guest_size_bytes, image_id);
        ForEachCPUPage(image.cpu_addr, image.guest_size_bytes,
                       [this, map_id](u64 page) { page_table[page].push_back(map_id); });
        image.map_view_id = map_id;
        return;
    }
    boost::container::small_vector<ImageViewId, 16> sparse_maps;
    ForEachSparseSegment(
        image, [this, image_id, &sparse_maps](GPUVAddr gpu_addr, DAddr cpu_addr, size_t size) {
            auto map_id = slot_map_views.insert(gpu_addr, cpu_addr, size, image_id);
            ForEachCPUPage(cpu_addr, size,
                           [this, map_id](u64 page) { page_table[page].push_back(map_id); });
            sparse_maps.push_back(map_id);
        });
    sparse_views.emplace(image_id, std::move(sparse_maps));
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, image_id](u64 page) {
        (*channel_state->sparse_page_table)[page].push_back(image_id);
    });
}

template <class P>
void TextureCache<P>::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already registered image");
    image.flags &= ~ImageFlagBits::Registered;
    image.flags &= ~ImageFlagBits::BadOverlap;
    lru_cache.Free(image.lru_index);
    const auto& clear_page_table =
        [image_id](u64 page, ::Common::unordered_map<u64, std::vector<ImageId>, Common::IdentityHash<u64>>& selected_page_table) {
            const auto page_it = selected_page_table.find(page);
            if (page_it == selected_page_table.end()) {
                ASSERT_MSG(false, "Unregistering unregistered page={:#x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageId>& image_ids = page_it->second;
            const auto vector_it = std::ranges::find(image_ids, image_id);
            if (vector_it == image_ids.end()) {
                ASSERT_MSG(false, "Unregistering unregistered image in page={:#x}",
                           page << YUZU_PAGEBITS);
                return;
            }
            image_ids.erase(vector_it);
        };
    // The page tables it was registered in: the GC may delete it while a channel of another
    // address space is bound.
    auto& gpu_page_table = gpu_page_table_storage[image.channel];
    auto& sparse_page_table = gpu_page_table_storage[image.channel + 1];
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [&](u64 page) {
        clear_page_table(page, gpu_page_table);
    });
    if (False(image.flags & ImageFlagBits::Sparse)) {
        const auto map_id = image.map_view_id;
        ForEachCPUPage(image.cpu_addr, image.guest_size_bytes, [this, map_id](u64 page) {
            const auto page_it = page_table.find(page);
            if (page_it == page_table.end()) {
                ASSERT_MSG(false, "Unregistering unregistered page={:#x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageMapId>& image_map_ids = page_it->second;
            const auto vector_it = std::ranges::find(image_map_ids, map_id);
            if (vector_it == image_map_ids.end()) {
                ASSERT_MSG(false, "Unregistering unregistered image in page={:#x}",
                           page << YUZU_PAGEBITS);
                return;
            }
            image_map_ids.erase(vector_it);
        });
        slot_map_views.erase(map_id);
        return;
    }
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [&](u64 page) {
        clear_page_table(page, sparse_page_table);
    });
    auto it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    auto& sparse_maps = it->second;
    for (auto& map_view_id : sparse_maps) {
        const auto& map_range = slot_map_views[map_view_id];
        const DAddr cpu_addr = map_range.cpu_addr;
        const std::size_t size = map_range.size;
        ForEachCPUPage(cpu_addr, size, [this, image_id](u64 page) {
            const auto page_it = page_table.find(page);
            if (page_it == page_table.end()) {
                ASSERT_MSG(false, "Unregistering unregistered page={:#x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageMapId>& image_map_ids = page_it->second;
            auto vector_it = image_map_ids.begin();
            while (vector_it != image_map_ids.end()) {
                ImageMapView& map = slot_map_views[*vector_it];
                if (map.image_id != image_id) {
                    vector_it++;
                    continue;
                }
                if (!map.picked) {
                    map.picked = true;
                }
                vector_it = image_map_ids.erase(vector_it);
            }
        });
        slot_map_views.erase(map_view_id);
    }
    sparse_views.erase(it);
}

template <class P>
void TextureCache<P>::TrackImage(ImageBase& image, ImageId image_id) {
    ASSERT(False(image.flags & ImageFlagBits::Tracked));
    image.flags |= ImageFlagBits::Tracked;
    if (False(image.flags & ImageFlagBits::Sparse)) {
        if (image.cpu_addr < ~(1ULL << 40)) {
            device_memory.UpdatePagesCachedCount(image.cpu_addr, image.guest_size_bytes, 1);
        }
        return;
    }
    if (True(image.flags & ImageFlagBits::Registered)) {
        auto it = sparse_views.find(image_id);
        ASSERT(it != sparse_views.end());
        auto& sparse_maps = it->second;
        for (auto& map_view_id : sparse_maps) {
            const auto& map = slot_map_views[map_view_id];
            const DAddr cpu_addr = map.cpu_addr;
            const std::size_t size = map.size;
            device_memory.UpdatePagesCachedCount(cpu_addr, size, 1);
        }
        return;
    }
    ForEachSparseSegment(image,
                         [this]([[maybe_unused]] GPUVAddr gpu_addr, DAddr cpu_addr, size_t size) {
                             device_memory.UpdatePagesCachedCount(cpu_addr, size, 1);
                         });
}

template <class P>
void TextureCache<P>::UntrackImage(ImageBase& image, ImageId image_id) {
    ASSERT(True(image.flags & ImageFlagBits::Tracked));
    image.flags &= ~ImageFlagBits::Tracked;
    if (False(image.flags & ImageFlagBits::Sparse)) {
        if (image.cpu_addr < ~(1ULL << 40)) {
            device_memory.UpdatePagesCachedCount(image.cpu_addr, image.guest_size_bytes, -1);
        }
        return;
    }
    ASSERT(True(image.flags & ImageFlagBits::Registered));
    auto it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    auto& sparse_maps = it->second;
    for (auto& map_view_id : sparse_maps) {
        const auto& map = slot_map_views[map_view_id];
        const DAddr cpu_addr = map.cpu_addr;
        const std::size_t size = map.size;
        device_memory.UpdatePagesCachedCount(cpu_addr, size, -1);
    }
}

template <class P>
void TextureCache<P>::NoteImageCreated(const Image& image) {
    if (!VideoCore::Perf::DetailedGpuProfileEnabled()) {
        return;
    }
    ChurnAddress& entry = churn_addresses[image.gpu_addr];
    ++entry.creates;
    entry.info = image.info;
}

template <class P>
void TextureCache<P>::NoteImageDeleted(const Image& image, ImageDeleteReason reason) {
    if (!VideoCore::Perf::DetailedGpuProfileEnabled()) {
        return;
    }
    const size_t index = static_cast<size_t>(reason);
    const bool young = frame_tick <= image.allocation_tick + 2;
    ++churn_deletes[index];
    churn_young_deletes[index] += young ? 1 : 0;
    churn_deleted_bytes[index] += image.guest_size_bytes;
    ChurnAddress& entry = churn_addresses[image.gpu_addr];
    ++entry.deletes;
    entry.young_deletes += young ? 1 : 0;
    entry.info = image.info;
    entry.last_reason = reason;
    entry.gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
}

template <class P>
void TextureCache<P>::ReportImageChurn() {
    static constexpr u64 WINDOW_FRAMES = 300;
    if (!VideoCore::Perf::DetailedGpuProfileEnabled() ||
        frame_tick < churn_window_start + WINDOW_FRAMES) {
        return;
    }
    static constexpr std::array<const char*, NUM_DELETE_REASONS> REASON_NAMES{
        "evicted", "evicted+download", "unmapped", "join dropped", "join merged", "superseded"};
    static constexpr std::array<const char*, NUM_INHERIT_FALLBACKS> FALLBACK_NAMES{
        "new address", "layout", "no predecessor", "newer overlap", "CPU data"};
    std::string reasons;
    for (size_t i = 0; i < NUM_DELETE_REASONS; ++i) {
        reasons += fmt::format("{}{} {} ({} within 2 frames, {} MiB)", i ? "; " : "",
                               REASON_NAMES[i], churn_deletes[i], churn_young_deletes[i],
                               churn_deleted_bytes[i] >> 20);
    }
    std::vector<std::pair<GPUVAddr, const ChurnAddress*>> hot;
    for (const auto& [addr, entry] : churn_addresses) {
        if (entry.creates >= 2) {
            hot.emplace_back(addr, &entry);
        }
    }
    std::ranges::sort(hot, [](const auto& lhs, const auto& rhs) {
        return lhs.second->creates > rhs.second->creates;
    });
    LOG_INFO(HW_GPU,
             "Texture churn over {} frames: {} addresses, {} recreated at least twice | "
             "deletes: {}",
             frame_tick - churn_window_start, churn_addresses.size(), hot.size(), reasons);
    std::string fallbacks;
    for (size_t i = 0; i < NUM_INHERIT_FALLBACKS; ++i) {
        fallbacks += fmt::format("{}{} {}", i ? ", " : "", FALLBACK_NAMES[i],
                                 churn_inherit_fallbacks[i]);
    }
    LOG_INFO(HW_GPU,
             "Size inheritance: {} took the previous size's contents on the GPU | "
             "uploaded instead: {}{}",
             churn_inherited, fallbacks, RenderTargetInheritance() ? "" : " (rt_inherit=0)");
    for (size_t i = 0; i < (std::min)(hot.size(), size_t{12}); ++i) {
        const ChurnAddress& entry = *hot[i].second;
        const ImageInfo& info = entry.info;
        LOG_INFO(HW_GPU,
                 "Texture churn: {:#x} created {}x, deleted {}x ({} within 2 frames, last: {}{}) | "
                 "{} {} {}x{}x{} levels {} layers {} samples {} block {}x{}x{} pitch {}",
                 hot[i].first, entry.creates, entry.deletes, entry.young_deletes,
                 entry.last_reason == ImageDeleteReason::Count
                     ? "none"
                     : REASON_NAMES[static_cast<size_t>(entry.last_reason)],
                 entry.gpu_modified ? ", GPU-modified" : "", info.type, info.format,
                 info.size.width, info.size.height, info.size.depth, info.resources.levels,
                 info.resources.layers, info.num_samples, info.block.width, info.block.height,
                 info.block.depth, info.pitch);
    }
    churn_addresses.clear();
    churn_deletes = {};
    churn_young_deletes = {};
    churn_deleted_bytes = {};
    churn_inherited = 0;
    churn_inherit_fallbacks = {};
    churn_window_start = frame_tick;
}

template <class P>
void TextureCache<P>::ReportLiveImages() {
    static constexpr u64 STEP_BYTES = 256_MiB;
    static constexpr u64 CHECK_FRAMES = 30;
    if (!VideoCore::Perf::DetailedGpuProfileEnabled() || frame_tick % CHECK_FRAMES != 0) {
        return;
    }
    struct Group {
        PixelFormat format;
        u32 width, height;
        s32 levels, layers;
        bool gpu_modified;
        u32 count = 0;
        u64 bytes = 0;
        u64 newest_use = 0;
    };
    static constexpr std::array<u64, 4> AGE_LIMITS{2, 60, 600, UINT64_MAX};
    std::array<u64, AGE_LIMITS.size()> age_bytes{};
    std::vector<Group> groups;
    u64 total_bytes = 0;
    u64 gpu_bytes = 0;
    u64 bad_overlap_bytes = 0;
    size_t total_count = 0;
    lru_cache.ForEachItemBelow(frame_tick, [&](ImageId id) {
        const Image& image = slot_images[id];
        const u64 bytes = HostSizeBytes(image);
        const u64 last_use = lru_cache.Tick(image.lru_index);
        const u64 age = frame_tick - (std::min)(last_use, frame_tick);
        const bool gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
        ++total_count;
        total_bytes += bytes;
        gpu_bytes += gpu_modified ? bytes : 0;
        bad_overlap_bytes += True(image.flags & ImageFlagBits::BadOverlap) ? bytes : 0;
        for (size_t i = 0; i < AGE_LIMITS.size(); ++i) {
            if (age < AGE_LIMITS[i]) {
                age_bytes[i] += bytes;
                break;
            }
        }
        const ImageInfo& info = image.info;
        const auto it = std::ranges::find_if(groups, [&](const Group& group) {
            return group.format == info.format && group.width == info.size.width &&
                   group.height == info.size.height && group.levels == info.resources.levels &&
                   group.layers == info.resources.layers && group.gpu_modified == gpu_modified;
        });
        Group& group = it != groups.end()
                           ? *it
                           : groups.emplace_back(Group{info.format, info.size.width,
                                                       info.size.height, info.resources.levels,
                                                       info.resources.layers, gpu_modified});
        ++group.count;
        group.bytes += bytes;
        group.newest_use = (std::max)(group.newest_use, last_use);
    });
    if (total_bytes < live_report_bytes + STEP_BYTES) {
        // Falling far below the last report re-arms it, so a later climb is logged again.
        if (total_bytes + STEP_BYTES * 2 < live_report_bytes) {
            live_report_bytes = total_bytes;
        }
        return;
    }
    live_report_bytes = total_bytes;
    LOG_INFO(HW_GPU,
             "Live images: {} MiB in {} images | GPU-written {} MiB, bad overlaps {} MiB | last "
             "used within 2 frames {} MiB, 60 frames {} MiB, 600 frames {} MiB, older {} MiB",
             total_bytes >> 20, total_count, gpu_bytes >> 20, bad_overlap_bytes >> 20,
             age_bytes[0] >> 20, age_bytes[1] >> 20, age_bytes[2] >> 20, age_bytes[3] >> 20);
    std::ranges::sort(groups, [](const Group& lhs, const Group& rhs) {
        return lhs.bytes > rhs.bytes;
    });
    for (size_t i = 0; i < (std::min)(groups.size(), size_t{16}); ++i) {
        const Group& group = groups[i];
        LOG_INFO(HW_GPU,
                 "Live images: {} MiB in {}x {} {}x{} levels {} layers {}{} | last used {} "
                 "frames ago",
                 group.bytes >> 20, group.count, group.format, group.width, group.height,
                 group.levels, group.layers, group.gpu_modified ? ", GPU-written" : "",
                 frame_tick - (std::min)(group.newest_use, frame_tick));
    }
}

template <class P>
u64 TextureCache<P>::HostSizeBytes(const ImageBase& image) const noexcept {
    u64 bytes = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
    if ((IsPixelFormatASTC(image.info.format) &&
         True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
        True(image.flags & ImageFlagBits::Converted)) {
        // What the host image holds: per image, since ASTC arrays may skip recompression.
        bytes = image.converted_size_bytes;
    }
    return Common::AlignUp(bytes, 1024);
}

template <class P>
void TextureCache<P>::DeleteImage(ImageId image_id, bool immediate_delete) {
    ImageBase& image = slot_images[image_id];
    if (AliasCapture::Wants(image)) {
        FullCapture::Event("tc_delete", fmt::format("{{\"image\":{},\"aliases\":{}}}",
                                                    AliasCapture::Describe(image),
                                                    image.aliased_images.size()));
    }
    if (image.HasScaled()) {
        total_used_memory -= GetScaledImageSizeBytes(image);
    }
    total_used_memory -= HostSizeBytes(image);
    const GPUVAddr gpu_addr = image.gpu_addr;
    const auto alloc_it = image_allocs_table.find(gpu_addr);
    if (alloc_it == image_allocs_table.end()) {
        ASSERT_MSG(false, "Trying to delete an image alloc that does not exist in address {:#x}",
                   gpu_addr);
        return;
    }
    const ImageAllocId alloc_id = alloc_it->second;
    std::vector<ImageId>& alloc_images = slot_image_allocs[alloc_id].images;
    const auto alloc_image_it = std::ranges::find(alloc_images, image_id);
    if (alloc_image_it == alloc_images.end()) {
        ASSERT_MSG(false, "Trying to delete an image that does not exist");
        return;
    }
    ASSERT_MSG(False(image.flags & ImageFlagBits::Tracked), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // A readback queued for this image and not recorded yet would read whatever takes its slot.
    std::erase_if(uncommitted_downloads, [image_id](const PendingDownload& download) {
        return download.is_swizzle && download.object_id == image_id;
    });

    // Mark render targets as dirty
    auto& dirty = maxwell3d->dirty.flags;
    dirty[Dirty::RenderTargets] = true;
    dirty[Dirty::ZetaBuffer] = true;
    for (size_t rt = 0; rt < NUM_RT; ++rt) {
        dirty[Dirty::ColorBuffer0 + rt] = true;
    }
    const std::span<const ImageViewId> image_view_ids = image.image_view_ids;
    for (const ImageViewId image_view_id : image_view_ids) {
        std::ranges::replace(render_targets.color_buffer_ids, image_view_id, ImageViewId{});
        if (render_targets.depth_buffer_id == image_view_id) {
            render_targets.depth_buffer_id = ImageViewId{};
        }
    }
    RemoveImageViewReferences(image_view_ids);
    RemoveFramebuffers(image_view_ids);

    for (const AliasedImage& alias : image.aliased_images) {
        ImageBase& other_image = slot_images[alias.id];
        [[maybe_unused]] const size_t num_removed_aliases =
            std::erase_if(other_image.aliased_images, [image_id](const AliasedImage& other_alias) {
                return other_alias.id == image_id;
            });
        other_image.CheckAliasState();
        ASSERT_MSG(num_removed_aliases == 1, "Invalid number of removed aliases: {}",
                   num_removed_aliases);
    }
    for (const ImageId overlap_id : image.overlapping_images) {
        ImageBase& other_image = slot_images[overlap_id];
        [[maybe_unused]] const size_t num_removed_overlaps = std::erase_if(
            other_image.overlapping_images,
            [image_id](const ImageId other_overlap_id) { return other_overlap_id == image_id; });
        other_image.CheckBadOverlapState();
        ASSERT_MSG(num_removed_overlaps == 1, "Invalid number of removed overlapps: {}",
                   num_removed_overlaps);
    }
    for (const ImageViewId image_view_id : image_view_ids) {
        if (!immediate_delete) {
            sentenced_image_view.Push(std::move(slot_image_views[image_view_id]));
        }
        slot_image_views.erase(image_view_id);
    }
    if (!immediate_delete) {
        // Sentenced images live on for a few frames; the backend can return their memory as soon
        // as the GPU is done with them (dynamic resolution supersedes ~60 MiB of them a frame).
        if constexpr (requires(Image& sentenced) { sentenced.ReleaseResources(); }) {
            slot_images[image_id].ReleaseResources();
        }
        sentenced_images.Push(std::move(slot_images[image_id]));
    }
    slot_images.erase(image_id);

    alloc_images.erase(alloc_image_it);
    if (alloc_images.empty()) {
        image_allocs_table.erase(alloc_it);
    }
    for (size_t c : active_channel_ids) {
        auto& channel_info = channel_storage[c];
        if constexpr (ENABLE_VALIDATION)
            for (auto& e : channel_info.image_view_ids)
                e.second = CORRUPT_ID;
        channel_info.graphics_image_table.Invalidate();
        channel_info.compute_image_table.Invalidate();
    }
    has_deleted_images = true;
    ++binding_epoch;
}

template <class P>
void TextureCache<P>::RemoveImageViewReferences(std::span<const ImageViewId> removed_views) {
    for (size_t c : active_channel_ids) {
        auto& channel_info = channel_storage[c];
        auto it = channel_info.image_views.begin();
        while (it != channel_info.image_views.end()) {
            const auto found = std::ranges::find(removed_views, it->second);
            if (found != removed_views.end()) {
                it = channel_info.image_views.erase(it);
            } else {
                ++it;
            }
        }
    }
}

template <class P>
void TextureCache<P>::RemoveFramebuffers(std::span<const ImageViewId> removed_views) {
    runtime.FlushDeferredClear();
    auto it = framebuffers.begin();
    while (it != framebuffers.end()) {
        if (it->first.Contains(removed_views)) {
            auto framebuffer_id = it->second;
            ASSERT(framebuffer_id);
            if (framebuffer_id == last_framebuffer_id) {
                last_framebuffer_id = {};
                last_framebuffer_serial = 0;
            }
            sentenced_framebuffers.Push(std::move(slot_framebuffers[framebuffer_id]));
            it = framebuffers.erase(it);
        } else {
            ++it;
        }
    }
}

template <class P>
void TextureCache<P>::MarkModification(ImageBase& image) noexcept {
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        VideoCommon::GpuWrittenPages::Mark(image.cpu_addr, image.cpu_addr_end - image.cpu_addr);
    }
    image.flags |= ImageFlagBits::GpuModified;
    image.modification_tick = ++modification_tick;
    if (!image.aliased_images.empty()) {
        // Its aliases now hold older contents: preparing them copies these.
        ++binding_epoch;
    }
}

template <class P>
void TextureCache<P>::SynchronizeAliases(ImageId image_id) {
    boost::container::small_vector<const AliasedImage*, 8> aliased_images;
    Image& image = slot_images[image_id];
    bool any_rescaled = True(image.flags & ImageFlagBits::Rescaled);
    bool any_modified = True(image.flags & ImageFlagBits::GpuModified);
    u64 most_recent_tick = image.modification_tick;
    for (const AliasedImage& aliased : image.aliased_images) {
        ImageBase& aliased_image = slot_images[aliased.id];
        if (image.modification_tick < aliased_image.modification_tick) {
            // The CPU wrote over that render, and this image has loaded what it wrote.
            if (image.info.num_samples != aliased_image.info.num_samples &&
                True(aliased_image.flags & ImageFlagBits::CpuModified) &&
                image.load_tick >= aliased_image.modification_tick) {
                continue;
            }
            most_recent_tick = (std::max)(most_recent_tick, aliased_image.modification_tick);
            aliased_images.push_back(&aliased);
            any_rescaled |= True(aliased_image.flags & ImageFlagBits::Rescaled);
            any_modified |= True(aliased_image.flags & ImageFlagBits::GpuModified);
        }
    }
    if (aliased_images.empty()) {
        return;
    }
    const bool can_rescale = ImageCanRescale(image);
    if (any_rescaled) {
        if (can_rescale) {
            ScaleUp(image);
        } else {
            ScaleDown(image);
        }
    }
    image.modification_tick = most_recent_tick;
    if (any_modified) {
        image.flags |= ImageFlagBits::GpuModified;
        VideoCommon::GpuWrittenPages::Mark(image.cpu_addr, image.cpu_addr_end - image.cpu_addr);
    }
    std::ranges::sort(aliased_images, [this](const AliasedImage* lhs, const AliasedImage* rhs) {
        const ImageBase& lhs_image = slot_images[lhs->id];
        const ImageBase& rhs_image = slot_images[rhs->id];
        return lhs_image.modification_tick < rhs_image.modification_tick;
    });
    const auto& resolution = Settings::values.resolution_info;
    for (const AliasedImage* const aliased : aliased_images) {
        if (AliasCapture::Wants(image)) {
            FullCapture::Event("tc_alias_sync",
                               fmt::format("{{\"dst\":{},\"src\":{},\"rescaled\":{},\"copies\":{}}}",
                                           AliasCapture::Describe(image),
                                           AliasCapture::Describe(slot_images[aliased->id]),
                                           any_rescaled, AliasCapture::DescribeCopies(aliased->copies)));
        }
        if (!resolution.active || !any_rescaled) {
            CopyImage(image_id, aliased->id, aliased->copies);
            continue;
        }
        Image& aliased_image = slot_images[aliased->id];
        if (!can_rescale) {
            ScaleDown(aliased_image);
            CopyImage(image_id, aliased->id, aliased->copies);
            continue;
        }
        ScaleUp(aliased_image);
        CopyImage(image_id, aliased->id, aliased->copies);
    }
}

template <class P>
void TextureCache<P>::PrepareImage(ImageId image_id, bool is_modification, bool invalidate) {
    Image& image = slot_images[image_id];
    if (invalidate) {
        image.flags &= ~(ImageFlagBits::CpuModified | ImageFlagBits::GpuModified);
        ++binding_epoch;
        if (False(image.flags & ImageFlagBits::Tracked)) {
            TrackImage(image, image_id);
        }
    } else {
        RefreshContents(image, image_id);
        if (AliasCapture::Wants(image) && image.info.resources.levels > 1) {
            std::string aliases = "[";
            for (const AliasedImage& aliased : image.aliased_images) {
                fmt::format_to(std::back_inserter(aliases), "{}{}", aliases.size() > 1 ? "," : "",
                               AliasCapture::Describe(slot_images[aliased.id]));
            }
            FullCapture::Event("tc_alias_state",
                               fmt::format("{{\"image\":{},\"modification\":{},\"aliases\":{}]}}",
                                           AliasCapture::Describe(image), is_modification,
                                           aliases));
        }
        if (!image.aliased_images.empty()) {
            SynchronizeAliases(image_id);
        }
    }
    if (is_modification) {
        MarkModification(image);
    }
    lru_cache.Touch(image.lru_index, frame_tick);
}

template <class P>
void TextureCache<P>::PrepareImageView(ImageViewId image_view_id, bool is_modification,
                                       bool invalidate) {
    if (!image_view_id) {
        return;
    }
    const ImageViewBase& image_view = slot_image_views[image_view_id];
    if (image_view.IsBuffer()) {
        return;
    }
    PrepareImage(image_view.image_id, is_modification, invalidate);
}

template <class P>
void TextureCache<P>::CopyImage(ImageId dst_id, ImageId src_id, std::vector<ImageCopy> copies) {
    Image& dst = slot_images[dst_id];
    Image& src = slot_images[src_id];
    const bool is_rescaled = True(src.flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ASSERT(True(dst.flags & ImageFlagBits::Rescaled));
        const bool both_2d{src.info.type == ImageType::e2D && dst.info.type == ImageType::e2D};
        const auto& resolution = Settings::values.resolution_info;
        for (auto& copy : copies) {
            copy.src_offset.x = resolution.ScaleUp(copy.src_offset.x);
            copy.dst_offset.x = resolution.ScaleUp(copy.dst_offset.x);
            copy.extent.width = resolution.ScaleUp(copy.extent.width);
            if (both_2d) {
                copy.src_offset.y = resolution.ScaleUp(copy.src_offset.y);
                copy.dst_offset.y = resolution.ScaleUp(copy.dst_offset.y);
                copy.extent.height = resolution.ScaleUp(copy.extent.height);
            }
        }
    }
    const auto dst_format_type = GetFormatType(dst.info.format);
    const auto src_format_type = GetFormatType(src.info.format);
    if (src_format_type == dst_format_type) {
        if (src.info.num_samples != dst.info.num_samples) {
            return runtime.CopyImageMSAA(dst, src, copies);
        }
        if constexpr (HAS_EMULATED_COPIES) {
            if (!runtime.CanImageBeCopied(dst, src)) {
                return runtime.EmulateCopyImage(dst, src, copies);
            }
        }
        return runtime.CopyImage(dst, src, copies);
    }
    UNIMPLEMENTED_IF(dst.info.type != ImageType::e2D);
    UNIMPLEMENTED_IF(src.info.type != ImageType::e2D);
    if (runtime.ShouldReinterpret(dst, src)) {
        return runtime.ReinterpretImage(dst, src, copies);
    }
    for (const ImageCopy& copy : copies) {
        UNIMPLEMENTED_IF(copy.dst_subresource.num_layers != 1);
        UNIMPLEMENTED_IF(copy.src_subresource.num_layers != 1);
        UNIMPLEMENTED_IF(copy.src_offset != Offset3D{});
        UNIMPLEMENTED_IF(copy.dst_offset != Offset3D{});

        const SubresourceBase dst_base{
            .level = copy.dst_subresource.base_level,
            .layer = copy.dst_subresource.base_layer,
        };
        const SubresourceBase src_base{
            .level = copy.src_subresource.base_level,
            .layer = copy.src_subresource.base_layer,
        };
        const SubresourceExtent dst_extent{.levels = 1, .layers = 1};
        const SubresourceExtent src_extent{.levels = 1, .layers = 1};
        const SubresourceRange dst_range{.base = dst_base, .extent = dst_extent};
        const SubresourceRange src_range{.base = src_base, .extent = src_extent};
        PixelFormat dst_format = dst.info.format;
        if (GetFormatType(src.info.format) == SurfaceType::DepthStencil &&
            GetFormatType(dst_format) == SurfaceType::ColorTexture &&
            BytesPerBlock(dst_format) == 4) {
            dst_format = PixelFormat::A8B8G8R8_UNORM;
        }
        const ImageViewInfo dst_view_info(ImageViewType::e2D, dst_format, dst_range);
        const ImageViewInfo src_view_info(ImageViewType::e2D, src.info.format, src_range);
        const auto [dst_framebuffer_id, dst_view_id] = RenderTargetFromImage(dst_id, dst_view_info);
        Framebuffer* const dst_framebuffer = &slot_framebuffers[dst_framebuffer_id];
        const ImageViewId src_view_id = FindOrEmplaceImageView(src_id, src_view_info);
        ImageView& dst_view = slot_image_views[dst_view_id];
        ImageView& src_view = slot_image_views[src_view_id];
        [[maybe_unused]] const Extent3D expected_size{
            .width = (std::min)(dst_view.size.width, src_view.size.width),
            .height = (std::min)(dst_view.size.height, src_view.size.height),
            .depth = (std::min)(dst_view.size.depth, src_view.size.depth),
        };
        const Extent3D scaled_extent = [is_rescaled, expected_size]() {
            if (!is_rescaled) {
                return expected_size;
            }
            const auto& resolution = Settings::values.resolution_info;
            return Extent3D{
                .width = resolution.ScaleUp(expected_size.width),
                .height = resolution.ScaleUp(expected_size.height),
                .depth = expected_size.depth,
            };
        }();
        UNIMPLEMENTED_IF(copy.extent != scaled_extent);

        runtime.ConvertImage(dst_framebuffer, dst_view, src_view);
    }
}

template <class P>
void TextureCache<P>::BindRenderTarget(ImageViewId* old_id, ImageViewId new_id) {
    if (*old_id == new_id) {
        return;
    }
    if (new_id) {
        const ImageViewBase& old_view = slot_image_views[new_id];
        if (True(old_view.flags & ImageViewFlagBits::PreemtiveDownload)) {
            // Once per batch: the copy is recorded at commit, after the last draw. A game that
            // renders the faces of a cube array binds a view of the same image for each one.
            const bool pending = std::ranges::any_of(
                uncommitted_downloads, [&old_view](const PendingDownload& download) {
                    return download.is_swizzle && download.object_id == old_view.image_id;
                });
            if (!pending) {
                const PendingDownload new_download{true, 0, old_view.image_id};
                uncommitted_downloads.emplace_back(new_download);
            }
        }
    }
    *old_id = new_id;
}

template <class P>
std::pair<FramebufferId, ImageViewId> TextureCache<P>::RenderTargetFromImage(
    ImageId image_id, const ImageViewInfo& view_info) {
    const ImageViewId view_id = FindOrEmplaceImageView(image_id, view_info);
    const ImageBase& image = slot_images[image_id];
    const bool is_rescaled = True(image.flags & ImageFlagBits::Rescaled);
    const bool is_color = GetFormatType(image.info.format) == SurfaceType::ColorTexture;
    const ImageViewId color_view_id = is_color ? view_id : ImageViewId{};
    const ImageViewId depth_view_id = is_color ? ImageViewId{} : view_id;
    Extent3D extent = MipSize(image.info.size, view_info.range.base.level);
    if (is_rescaled) {
        const auto& resolution = Settings::values.resolution_info;
        extent.width = resolution.ScaleUp(extent.width);
        if (image.info.type == ImageType::e2D) {
            extent.height = resolution.ScaleUp(extent.height);
        }
    }
    const u32 num_samples = image.info.num_samples;
    const auto [samples_x, samples_y] = SamplesLog2(num_samples);
    const FramebufferId framebuffer_id = GetFramebufferId(RenderTargets{
        .color_buffer_ids = {color_view_id},
        .depth_buffer_id = depth_view_id,
        .size = {extent.width >> samples_x, extent.height >> samples_y},
        .is_rescaled = is_rescaled,
    });
    return {framebuffer_id, view_id};
}

template <class P>
bool TextureCache<P>::IsFullClear(ImageViewId id) {
    if (!id) {
        return true;
    }
    const ImageViewBase& image_view = slot_image_views[id];
    const ImageBase& image = slot_images[image_view.image_id];
    const Extent3D size = image_view.size;
    const auto& regs = maxwell3d->regs;
    const auto& scissor = regs.scissor_test[0];
    if (image.info.resources.levels > 1 || image.info.resources.layers > 1) {
        // Images with multiple resources can't be cleared in a single call
        return false;
    }
    if (regs.clear_control.use_scissor == 0) {
        // If scissor testing is disabled, the clear is always full
        return true;
    }
    // Make sure the clear covers all texels in the subresource
    return scissor.min_x == 0 && scissor.min_y == 0 && scissor.max_x >= size.width &&
           scissor.max_y >= size.height;
}

template <class P>
void TextureCache<P>::CreateChannel(struct Tegra::Control::ChannelState& channel) {
    VideoCommon::ChannelSetupCaches<TextureCacheChannelInfo>::CreateChannel(channel);
    const auto it = channel_map.find(channel.bind_id);
    auto* this_state = &channel_storage[it->second];
    const auto& this_as_ref = address_spaces[channel.memory_manager->GetID()];
    this_state->gpu_page_table = &gpu_page_table_storage[this_as_ref.storage_id * 2];
    this_state->sparse_page_table = &gpu_page_table_storage[this_as_ref.storage_id * 2 + 1];
    this_state->gpu_page_table_index = this_as_ref.storage_id * 2;
}

/// Bind a channel for execution.
template <class P>
void TextureCache<P>::OnGPUASRegister([[maybe_unused]] size_t map_id) {
    gpu_page_table_storage.emplace_back();
    gpu_page_table_storage.emplace_back();
}

} // namespace VideoCommon
