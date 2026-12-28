// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <fmt/format.h>

#include <spirv_to_dxil.h>

#include "common/bug_tracker.h"
#include "common/logging.h"
#include "common/settings.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/transform_feedback_storage.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_d3d12/d3d12_log.h"
#include "video_core/renderer_d3d12/d3d12_draw_targets.h"
#include "video_core/renderer_d3d12/d3d12_maxwell_to_d3d12.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_d3d12/d3d12_rasterizer.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"

// The graphics state of a draw: render targets, viewports, scissors, dynamic state and
// root arguments, set only when they differ from what the command list holds.

namespace D3D12 {

namespace {
std::atomic<bool> stencil_face_splits{true};
} // Anonymous namespace

void SetStencilFaceSplits(bool enabled) {
    stencil_face_splits.store(enabled, std::memory_order_relaxed);
}

bool StencilFaceSplitsEnabled() noexcept {
    return stencil_face_splits.load(std::memory_order_relaxed);
}

namespace {

/// The words of a guest constant buffer in [first, first + count), "-" past its end.
std::string ConstBufferWords(Tegra::MemoryManager& gpu_memory,
                             const Tegra::Engines::ConstBufferInfo& info, u32 first, u32 count) {
    std::string words = fmt::format("addr={:x} size={} [{}]", info.address, info.size, first);
    for (u32 index = first; index < first + count; ++index) {
        if (!info.enabled || (index + 1) * sizeof(u32) > info.size) {
            words += " -";
            continue;
        }
        u32 value{};
        gpu_memory.ReadBlockUnsafe(info.address + index * sizeof(u32), &value, sizeof(value));
        words += fmt::format(" {:x}", value);
    }
    return words;
}

} // Anonymous namespace

void RasterizerD3D12::TraceWatchedVertexShader(u64 vertex_shader) {
    // dump_shader's vertex shaders: the words their buffers 0 and 3 hold around what the morph
    // loop reads (c0 272..300 storage buffer pointers, c3 224 stride and 228 count).
    const auto& buffers = maxwell3d->state.shader_stages[0].const_buffers;
    const std::string c0 = ConstBufferWords(*gpu_memory, buffers[0], 64, 16);
    const std::string c3 = ConstBufferWords(*gpu_memory, buffers[3], 52, 8);
    TraceGpuDetail(fmt::format("watched VS={:016x} c0 {} | c3 {}", vertex_shader, c0, c3));
    // The log only gets c3 when it changes: c0 moves every frame.
    static std::unordered_map<u64, std::string> last_logged;
    if (std::string& last = last_logged[vertex_shader]; last != c3) {
        LOG_INFO(Render, "D3D12: watched VS {:016x} tick {} c3 {} (c0 {})", vertex_shader,
                 scheduler.CurrentTick(), c3, c0);
        last = c3;
    }
}

void RasterizerD3D12::BindDrawState(const GraphicsPipeline& pipeline,
                                    const PipelineBindings& bindings,
                                    const Framebuffer& framebuffer, const DrawParams& params,
                                    Maxwell::PrimitiveTopology topology,
                                    std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> compatible_targets,
                                    bool pending) {
    const auto& regs = maxwell3d->regs;
    const PipelineLayout& layout = pipeline.Layout();
    CommandStream* const cmd = scheduler.CommandList();

    // Another pass (texture blit, present, overlay...) bound its own root signature, targets,
    // viewport or topology since the last draw: rebind those. The heaps are the shared ones.
    if (command_state.writes_seen != cmd->GraphicsWrites()) {
        InvalidateGraphicsState();
    }
    if (!command_state.heaps_bound) {
        ID3D12DescriptorHeap* const heaps[] = {descriptor_ring.Heap(), sampler_heap.Heap()};
        cmd->SetDescriptorHeaps(2, heaps);
        command_state.heaps_bound = true;
    }
    if (!command_state.valid || command_state.graphics_root != layout.Handle()) {
        cmd->SetGraphicsRootSignature(layout.Handle());
        command_state.graphics_root = layout.Handle();
        command_state.root_args = {};
    }
    if (!pending) {
        scheduler.SetPipelineState(pipeline.Handle());
    }
    MarkGpuCommands(cmd, "draw VS/PS", pipeline.Key().unique_hashes[1],
                    pipeline.Key().unique_hashes[5]);

    const auto selected_targets = DrawColorTargets(
        compatible_targets.empty() ? framebuffer.ColorTargets() : compatible_targets,
        pipeline.BoundColorTargets(), texture_runtime.NullRenderTarget(
            MaxwellToD3D12::SampleCount(pipeline.Key().state.msaa_mode) > 1));
    const std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> color_targets{
        selected_targets.data(), DrawColorTargetCount(framebuffer.ColorTargets().size(),
                                                     pipeline.BoundColorTargets())};
    const D3D12_CPU_DESCRIPTOR_HANDLE depth = framebuffer.DepthTarget(bindings.depth_sampled);
    if (GpuDiagnosticsEnabled()) {
        TraceGpuDetail(fmt::format(
            "draw tick={} PSO={} VS={:016x} PS={:016x} vertices={} instances={} indexed={} first={} base={} topology={} table={:x} samplers={:x} DSV={:x} depth_fmt={}",
            scheduler.CurrentTick(), static_cast<void*>(pipeline.Handle()),
            pipeline.Key().unique_hashes[1], pipeline.Key().unique_hashes[5],
            params.num_vertices, params.num_instances, params.is_indexed, params.first_index,
            params.base_vertex, static_cast<u32>(topology), bindings.resource_table.ptr,
            bindings.sampler_table.ptr, depth.ptr, static_cast<u32>(framebuffer.DepthFormat())));
        if (IsDumpedShader(pipeline.Key().unique_hashes[1])) [[unlikely]] {
            TraceWatchedVertexShader(pipeline.Key().unique_hashes[1]);
        }
        if (framebuffer.DepthImageId() != VideoCommon::ImageId{} && framebuffer.Images()) {
            TraceGpuDetail(fmt::format("depth tick={} resource={} sampled={}", scheduler.CurrentTick(),
                static_cast<void*>((*framebuffer.Images())[framebuffer.DepthImageId()].Handle()), bindings.depth_sampled));
        }
        for (size_t index = 0; index < color_targets.size(); ++index) {
            ID3D12Resource* resource = nullptr;
            if (framebuffer.HasColor(index) && framebuffer.Images()) {
                resource = (*framebuffer.Images())[framebuffer.ColorImageId(index)].Handle();
            }
            TraceGpuDetail(fmt::format("RT tick={} slot={} descriptor={:x} resource={} format={}",
                scheduler.CurrentTick(), index, color_targets[index].ptr,
                static_cast<void*>(resource), static_cast<u32>(framebuffer.ColorFormat(index))));
        }
    }
    bool targets_changed = !command_state.valid ||
                           command_state.num_color_targets != color_targets.size() ||
                           command_state.depth_target != depth.ptr;
    for (size_t index = 0; index < color_targets.size(); ++index) {
        targets_changed |= command_state.color_targets[index] != color_targets[index].ptr;
    }
    if (targets_changed) {
        // Diagnose overlapping guest attachments before the debug queue loses their context.
        // Do not remove an attachment without knowing whether the shader writes it.
        if (Settings::values.renderer_debug.GetValue()) {
            static u32 overlap_reports{};
            for (size_t a = 0; a < color_targets.size() && overlap_reports < 16; ++a) {
                if (!framebuffer.HasColor(a) || !(pipeline.BoundColorTargets() >> a & 1U)) continue;
                for (size_t b = a + 1; b < color_targets.size() && overlap_reports < 16; ++b) {
                    if (!framebuffer.HasColor(b) || !(pipeline.BoundColorTargets() >> b & 1U) ||
                        framebuffer.ColorImageId(a) != framebuffer.ColorImageId(b) ||
                        framebuffer.ColorOnCopy(a) != framebuffer.ColorOnCopy(b)) continue;
                    const auto base_a = framebuffer.ColorBase(a);
                    const auto base_b = framebuffer.ColorBase(b);
                    if (base_a.level != base_b.level ||
                        s64{base_a.layer} + framebuffer.ColorLayers(a) <= base_b.layer ||
                        s64{base_b.layer} + framebuffer.ColorLayers(b) <= base_a.layer) continue;
                    const auto mask_a = pipeline.Key().state.attachments[a].Mask();
                    const auto mask_b = pipeline.Key().state.attachments[b].Mask();
                    LOG_WARNING(Render,
                        "D3D12: overlapping RTV slots {}/{} image @{:x} copy {} "
                        "mip {} layers {}+{}/{}+{} descriptors {:x}/{:x} formats {}/{} "
                        "write masks {}{}{}{}/{}{}{}{} VS {:016x} PS {:016x}",
                        a, b, framebuffer.ColorImage(a)->gpu_addr, framebuffer.ColorOnCopy(a),
                        base_a.level, base_a.layer, framebuffer.ColorLayers(a),
                        base_b.layer, framebuffer.ColorLayers(b), color_targets[a].ptr,
                        color_targets[b].ptr, static_cast<u32>(framebuffer.ColorFormat(a)),
                        static_cast<u32>(framebuffer.ColorFormat(b)),
                        mask_a[0], mask_a[1], mask_a[2], mask_a[3],
                        mask_b[0], mask_b[1], mask_b[2], mask_b[3],
                        pipeline.Key().unique_hashes[1], pipeline.Key().unique_hashes[5]);
                    ++overlap_reports;
                }
            }
        }
        cmd->OMSetRenderTargets(static_cast<UINT>(color_targets.size()),
                                color_targets.empty() ? nullptr : color_targets.data(), FALSE,
                                depth.ptr ? &depth : nullptr);
        command_state.num_color_targets = static_cast<u32>(color_targets.size());
        command_state.color_targets.fill(0);
        for (size_t index = 0; index < color_targets.size(); ++index) {
            command_state.color_targets[index] = color_targets[index].ptr;
        }
        command_state.depth_target = depth.ptr;
    }

    if (!command_state.valid || state_tracker.TouchViewports()) {
        command_state.viewport = UpdateViewports(cmd);
        // Lower-left scissors depend on the surface clip too, as in Vulkan.
        maxwell3d->dirty.flags[Vulkan::Dirty::Scissors] = true;
    }
    if (!command_state.valid || state_tracker.TouchScissors()) {
        UpdateScissors(cmd);
    }
    // Constant-alpha factors in the color equation read the constant's RGB on D3D12.
    const std::array blend_factor =
        pipeline.BlendConstantAlpha()
            ? std::array{regs.blend_color.a, regs.blend_color.a, regs.blend_color.a,
                         regs.blend_color.a}
            : std::array{regs.blend_color.r, regs.blend_color.g, regs.blend_color.b,
                         regs.blend_color.a};
    if (!command_state.valid || state_tracker.TouchBlendConstants() ||
        command_state.blend_factor != blend_factor) {
        cmd->OMSetBlendFactor(blend_factor.data());
        command_state.blend_factor = blend_factor;
    }
    if (pipeline.DepthBounds()) {
        // D3D12 requires 0 <= min <= max <= 1; a NaN bound opens that side of the range.
        const auto clamp = [](float value, float fallback) {
            return std::isnan(value) ? fallback : std::clamp(value, 0.0f, 1.0f);
        };
        const float min = clamp(regs.depth_bounds[0], 0.0f);
        const float max = std::max(min, clamp(regs.depth_bounds[1], 1.0f));
        const std::array bounds{min, max};
        if (!command_state.valid || command_state.depth_bounds != bounds) {
            cmd->OMSetDepthBounds(min, max);
            command_state.depth_bounds = bounds;
        }
    }
    // D3D12 has a single reference for both faces (DrawStencilFaces handles a back one).
    if (!command_state.valid || state_tracker.TouchStencilReference() ||
        command_state.stencil_ref != regs.stencil_front_ref) {
        cmd->OMSetStencilRef(regs.stencil_front_ref);
        command_state.stencil_ref = regs.stencil_front_ref;
    }

    SetGraphicsRootArguments(cmd, pipeline, bindings, params);

    // Emulated tessellation sets its own topologies (TessEmulation).
    const bool emulates_tess = pipeline.TessPlan().Active();
    const D3D12_PRIMITIVE_TOPOLOGY_TYPE pso_topology = pipeline.TopologyType();
    const D3D12_PRIMITIVE_TOPOLOGY d3d_topology =
        emulates_tess ? command_state.topology
                      : MaxwellToD3D12::DrawTopology(pso_topology, topology, regs.patch_vertices);
    if (!emulates_tess && MaxwellToD3D12::PrimitiveTopologyType(topology) != pso_topology &&
        topology != Maxwell::PrimitiveTopology::Patches) [[unlikely]] {
        // The draw is safe but wrong: it got a pipeline built for other primitives.
        BUG_TRACK_KEY(UnsupportedState, pipeline.KeyHash(),
                      "draw topology {} on a pipeline of topology type {}, VS {:016x}",
                      static_cast<u32>(topology), static_cast<u32>(pso_topology),
                      pipeline.Key().unique_hashes[1]);
    }
    if (!command_state.valid || command_state.topology != d3d_topology) {
        cmd->IASetPrimitiveTopology(d3d_topology);
        command_state.topology = d3d_topology;
    }
    buffer_runtime.ApplyGeometry(cmd);
    // Last: nothing after it may submit the list before the draw.
    if (layout.StreamOutput() && regs.transform_feedback_enabled != 0 && !emulates_tess) {
        stream_output.Bind(cmd, regs, buffer_runtime.TransformFeedbackBindings());
    }
    command_state.valid = true;
    command_state.writes_seen = cmd->GraphicsWrites();
}

bool RasterizerD3D12::BeginStencilFaces(GraphicsPipeline& pipeline,
                                        Maxwell::PrimitiveTopology topology) {
    const auto& regs = maxwell3d->regs;
    const auto& hashes = pipeline.Key().unique_hashes;
    // Only triangles have a back face; a geometry or tessellation stage may turn them into
    // something else, and drawing twice would capture stream output twice.
    const bool triangles = topology == Maxwell::PrimitiveTopology::Triangles ||
                           topology == Maxwell::PrimitiveTopology::TriangleStrip ||
                           topology == Maxwell::PrimitiveTopology::TriangleFan ||
                           topology == Maxwell::PrimitiveTopology::Quads ||
                           topology == Maxwell::PrimitiveTopology::QuadStrip ||
                           topology == Maxwell::PrimitiveTopology::Polygon ||
                           topology == Maxwell::PrimitiveTopology::TrianglesAdjacency ||
                           topology == Maxwell::PrimitiveTopology::TriangleStripAdjacency;
    const bool plain = triangles && hashes[2] == 0 && hashes[3] == 0 && hashes[4] == 0 &&
                       !pipeline.Layout().StreamOutput();
    const auto warn = [&] {
        BUG_TRACK(UnsupportedState,
                  "different front and back stencil state (reference {}/{}, compare mask "
                  "{:02x}/{:02x}, write mask {:02x}/{:02x}); the front one is used",
                  regs.stencil_front_ref, regs.stencil_back_ref,
                  static_cast<u8>(regs.stencil_front_func_mask),
                  static_cast<u8>(regs.stencil_back_func_mask),
                  static_cast<u8>(regs.stencil_front_mask), static_cast<u8>(regs.stencil_back_mask));
        WarnOnceLog(logged_stencil_ref,
                    "different front and back stencil state; using the front");
    };
    if (!plain) {
        warn();
        return false;
    }
    CommandStream* const cmd = scheduler.CommandList();
    const auto set_reference = [&](u32 reference) {
        cmd->OMSetStencilRef(reference);
        command_state.stencil_ref = reference;
    };
    const auto& dynamic = pipeline.Key().state.dynamic_state;
    if (dynamic.cull_enable != 0) {
        // One face is drawn already: it just needs its own reference and masks.
        if (dynamic.CullFace() == Maxwell::CullFace::Front) {
            const bool own_masks =
                static_cast<u8>(regs.stencil_back_func_mask) != pipeline.Key().stencil_read_mask ||
                static_cast<u8>(regs.stencil_back_mask) != pipeline.Key().stencil_write_mask;
            if (own_masks) {
                if (ID3D12PipelineState* const back_faces = BackFaces(pipeline)) {
                    scheduler.SetPipelineState(back_faces);
                } else {
                    warn();
                }
            }
            set_reference(regs.stencil_back_ref);
        }
        return false;
    }
    ID3D12PipelineState* const front_faces = pipeline.CulledHandle(D3D12_CULL_MODE_BACK);
    ID3D12PipelineState* const back_faces = BackFaces(pipeline);
    if (!front_faces || !back_faces) {
        warn();
        return false;
    }
    scheduler.SetPipelineState(front_faces);
    VideoCore::Perf::Add(VideoCore::Perf::Counter::StencilFaceSplits, 1);
    return true;
}

ID3D12PipelineState* RasterizerD3D12::BackFaces(GraphicsPipeline& pipeline) {
    const auto& regs = maxwell3d->regs;
    return pipeline.CulledHandle(D3D12_CULL_MODE_FRONT, static_cast<u8>(regs.stencil_back_func_mask),
                                 static_cast<u8>(regs.stencil_back_mask));
}

void RasterizerD3D12::NextStencilFace(GraphicsPipeline& pipeline) {
    scheduler.SetPipelineState(BackFaces(pipeline));
    const u32 reference = maxwell3d->regs.stencil_back_ref;
    scheduler.CommandList()->OMSetStencilRef(reference);
    command_state.stencil_ref = reference;
}

void RasterizerD3D12::SetGraphicsRootArguments(CommandStream* cmd,
                                               const GraphicsPipeline& pipeline,
                                               const PipelineBindings& bindings,
                                               const DrawParams& params) {
    const PipelineLayout& layout = pipeline.Layout();
    // Consecutive draws of one pipeline mostly repeat their root arguments: only changes are set.
    auto& cached = command_state.root_args;
    if (!cached.valid || cached.push_constants != bindings.push_constants) {
        cmd->SetGraphicsRoot32BitConstants(PipelineLayout::PUSH_CONSTANTS_INDEX,
                                           PUSH_CONSTANT_WORDS, bindings.push_constants.data(), 0);
        cached.push_constants = bindings.push_constants;
    }
    if (pipeline.ShaderBlendConstants()) {
        const auto& blend_color = maxwell3d->regs.blend_color;
        const std::array<f32, BLEND_CONSTANT_WORDS> constants{blend_color.r, blend_color.g,
                                                              blend_color.b, blend_color.a};
        cmd->SetGraphicsRoot32BitConstants(PipelineLayout::PUSH_CONSTANTS_INDEX,
                                           BLEND_CONSTANT_WORDS, constants.data(),
                                           PUSH_CONSTANT_WORDS);
    }
    if (layout.StageConstants()) {
        const std::array<f32, STAGE_CONSTANT_WORDS> constants = StageConstants(pipeline, bindings);
        cmd->SetGraphicsRoot32BitConstants(PipelineLayout::PUSH_CONSTANTS_INDEX,
                                           STAGE_CONSTANT_WORDS, constants.data(),
                                           PUSH_CONSTANT_WORDS + BLEND_CONSTANT_WORDS);
    }
    if (layout.PolygonStipple()) {
        const auto& pattern = maxwell3d->regs.polygon_stipple_pattern;
        cmd->SetGraphicsRoot32BitConstants(
            PipelineLayout::PUSH_CONSTANTS_INDEX, POLYGON_STIPPLE_WORDS,
            pattern.data(), PUSH_CONSTANT_WORDS + BLEND_CONSTANT_WORDS + STAGE_CONSTANT_WORDS);
    }
    dxil_spirv_vertex_runtime_data runtime_data{};
    runtime_data.first_vertex = params.runtime_first_vertex;
    runtime_data.base_instance = params.base_instance;
    runtime_data.is_indexed_draw = params.is_indexed;
    runtime_data.yz_flip_mask = command_state.viewport.yz_flip_mask;
    runtime_data.viewport_width = command_state.viewport.width;
    runtime_data.viewport_height = command_state.viewport.height;
    constexpr size_t runtime_size = sizeof(runtime_data) / sizeof(u32);
    static_assert(runtime_size <= std::tuple_size_v<decltype(cached.runtime_words)>);
    std::array<u32, std::tuple_size_v<decltype(cached.runtime_words)>> runtime_words{};
    std::memcpy(runtime_words.data(), &runtime_data, sizeof(runtime_data));
    if (VideoCommon::FullCapture::Active()) VideoCommon::FullCapture::Data("graphics_runtime",
        fmt::format("{{\"op\":{}}}", full_capture_operation),
        {reinterpret_cast<const u8*>(&runtime_data), sizeof(runtime_data)});
    if (!cached.valid || cached.runtime_words != runtime_words) {
        cmd->SetGraphicsRoot32BitConstants(
            PipelineLayout::RUNTIME_DATA_INDEX,
            std::min<UINT>(layout.RuntimeDataWords(), static_cast<UINT>(runtime_size)),
            runtime_words.data(), 0);
        cached.runtime_words = runtime_words;
    }
    if (layout.ResourceTableIndex() != PipelineLayout::NO_TABLE &&
        (!cached.valid || cached.resource_table != bindings.resource_table.ptr)) {
        cmd->SetGraphicsRootDescriptorTable(layout.ResourceTableIndex(), bindings.resource_table);
        cached.resource_table = bindings.resource_table.ptr;
    }
    if (layout.SamplerTableIndex() != PipelineLayout::NO_TABLE &&
        (!cached.valid || cached.sampler_table != bindings.sampler_table.ptr)) {
        cmd->SetGraphicsRootDescriptorTable(layout.SamplerTableIndex(), bindings.sampler_table);
        cached.sampler_table = bindings.sampler_table.ptr;
    }
    for (u32 slot = 0; slot < layout.NumRootCbvs(); ++slot) {
        const D3D12_GPU_VIRTUAL_ADDRESS address = bindings.root_cbvs[slot];
        if (!cached.valid || cached.root_cbvs[slot] != address) {
            cmd->SetGraphicsRootConstantBufferView(layout.RootCbvIndex() + slot, address);
            cached.root_cbvs[slot] = address;
        }
    }
    if (layout.IntegerSamplerIndex() != PipelineLayout::NO_TABLE && bindings.integer_samplers &&
        (!cached.valid || cached.integer_samplers != bindings.integer_samplers)) {
        cmd->SetGraphicsRootConstantBufferView(layout.IntegerSamplerIndex(),
                                               bindings.integer_samplers);
        cached.integer_samplers = bindings.integer_samplers;
    }
    if (layout.TextureRemapIndex() != PipelineLayout::NO_TABLE && bindings.texture_remap &&
        (!cached.valid || cached.texture_remap != bindings.texture_remap)) [[unlikely]] {
        cmd->SetGraphicsRootConstantBufferView(layout.TextureRemapIndex(), bindings.texture_remap);
        cached.texture_remap = bindings.texture_remap;
    }
    if (layout.LocalMemoryScratchIndex() != PipelineLayout::NO_TABLE) [[unlikely]] {
        const D3D12_GPU_VIRTUAL_ADDRESS pool = local_memory_pool.Address(
            pipeline_cache.LocalMemoryScratchLanes(), pipeline.LocalMemoryScratchWords());
        if (!cached.valid || cached.local_memory_scratch != pool) {
            cmd->SetGraphicsRootUnorderedAccessView(layout.LocalMemoryScratchIndex(), pool);
            cached.local_memory_scratch = pool;
        }
    }
    if (layout.TransformFeedbackConstantsIndex() != PipelineLayout::NO_TABLE) [[unlikely]] {
        SetTransformFeedbackArguments(cmd, layout, params);
    }
    cached.valid = true;
}

std::array<f32, STAGE_CONSTANT_WORDS> RasterizerD3D12::StageConstants(
    const GraphicsPipeline& pipeline, const PipelineBindings& bindings) const {
    const auto& regs = maxwell3d->regs;
    std::array<f32, STAGE_CONSTANT_WORDS> constants{};
    if (pipeline.Key().unique_hashes[3] != 0) {
        const auto& lod = regs.tessellation.lod;
        constants = {lod.outer[0], lod.outer[1], lod.outer[2], lod.outer[3],
                     lod.inner[0], lod.inner[1], 0.0f,         0.0f};
    } else {
        // Signed, as SetViewports works out each orientation: the point's top left corner is
        // where its coordinates start, whichever way the guest's y runs.
        const auto& viewport = regs.viewport_transform[0];
        f32 height = viewport.scale_y * 2.0f;
        if (regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft) {
            height = -height;
        }
        if (viewport.swizzle.y == Maxwell::ViewportSwizzle::NegativeY) {
            height = -height;
        }
        constants[0] = regs.line_anti_alias_enable != 0 ? regs.line_width_smooth
                                                        : regs.line_width_aliased;
        constants[4] = viewport.scale_x != 0.0f ? viewport.scale_x * 2.0f : 1.0f;
        constants[5] = height != 0.0f ? height : 1.0f;
    }
    constants[Shader::Optimization::MIRROR_BORDER_FIRST_CONSTANT] =
        static_cast<f32>(bindings.mirror_border_masks[0]);
    constants[Shader::Optimization::MIRROR_BORDER_FIRST_CONSTANT + 1] =
        static_cast<f32>(bindings.mirror_border_masks[1]);
    return constants;
}

void RasterizerD3D12::SetTessControlRootArguments(CommandStream* cmd,
                                                  const GraphicsPipeline& pipeline,
                                                  const PipelineBindings& bindings) {
    // The compute root holds none of the draw's: all of them, but the runtime data
    // (TessEmulation::Control sets the compute one).
    const PipelineLayout& layout = pipeline.Layout();
    cmd->SetComputeRoot32BitConstants(PipelineLayout::PUSH_CONSTANTS_INDEX, PUSH_CONSTANT_WORDS,
                                      bindings.push_constants.data(), 0);
    if (layout.StageConstants()) {
        const std::array<f32, STAGE_CONSTANT_WORDS> constants = StageConstants(pipeline, bindings);
        cmd->SetComputeRoot32BitConstants(PipelineLayout::PUSH_CONSTANTS_INDEX,
                                          STAGE_CONSTANT_WORDS, constants.data(),
                                          PUSH_CONSTANT_WORDS + BLEND_CONSTANT_WORDS);
    }
    if (layout.ResourceTableIndex() != PipelineLayout::NO_TABLE) {
        cmd->SetComputeRootDescriptorTable(layout.ResourceTableIndex(), bindings.resource_table);
    }
    if (layout.SamplerTableIndex() != PipelineLayout::NO_TABLE) {
        cmd->SetComputeRootDescriptorTable(layout.SamplerTableIndex(), bindings.sampler_table);
    }
    for (u32 slot = 0; slot < layout.NumRootCbvs(); ++slot) {
        cmd->SetComputeRootConstantBufferView(layout.RootCbvIndex() + slot,
                                              bindings.root_cbvs[slot]);
    }
    if (layout.IntegerSamplerIndex() != PipelineLayout::NO_TABLE && bindings.integer_samplers) {
        cmd->SetComputeRootConstantBufferView(layout.IntegerSamplerIndex(),
                                              bindings.integer_samplers);
    }
}

void RasterizerD3D12::SetTransformFeedbackArguments(CommandStream* cmd,
                                                    const PipelineLayout& layout,
                                                    const DrawParams& params) {
    namespace Xfb = Shader::TransformFeedbackStorage;
    // Vertex N of the draw goes to slot N, which is where Maxwell writes it only for lists drawn
    // without indices.
    if (params.is_indexed && !logged_indexed_transform_feedback) {
        logged_indexed_transform_feedback = true;
        LOG_WARNING(Render, "D3D12: transform feedback of an indexed or emulated-topology draw is "
                            "written in vertex order");
    }
    const auto& buffers = buffer_runtime.TransformFeedbackBindings();
    std::array<u32, Xfb::CONSTANT_WORDS> constants{};
    constants[Xfb::VERTEX_COUNT_WORD] = params.num_vertices;
    constants[Xfb::DISCARD_WORD] = maxwell3d->regs.rasterize_enable == 0 ? 1 : 0;
    for (u32 index = 0; index < Xfb::NUM_BUFFERS; ++index) {
        constants[Xfb::SIZE_WORD + index] = buffers[index].size / 4;
    }
    cmd->SetGraphicsRoot32BitConstants(layout.TransformFeedbackConstantsIndex(),
                                       Xfb::CONSTANT_WORDS, constants.data(), 0);
    const auto& indices = layout.TransformFeedbackBufferIndices();
    for (u32 index = 0; index < Xfb::NUM_BUFFERS; ++index) {
        if (indices[index] != PipelineLayout::NO_TABLE) {
            if (buffers[index].buffer) {
                buffers[index].buffer->Transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            cmd->SetGraphicsRootUnorderedAccessView(indices[index], buffers[index].address);
        }
    }
}

void RasterizerD3D12::InvalidateGraphicsState() {
    command_state.valid = false;
    command_state.graphics_root = nullptr;
}

void RasterizerD3D12::InvalidateCommandListState() {
    command_state = {};
    buffer_runtime.InvalidateGeometry();
    state_invalidation_pending = channel_bound;
}

void RasterizerD3D12::ApplyPendingStateInvalidation() {
    if (state_invalidation_pending && channel_bound) {
        // Only what a new command list loses, as Vulkan's scheduler does: the vertex buffers (the
        // index buffer and everything in command_state is set again anyway) and the state the
        // pipeline key rereads. Render targets, shaders and descriptors live in the caches and
        // stay valid; marking them dirty made the next draw resolve them all again.
        state_tracker.InvalidateCommandBufferState();
        state_invalidation_pending = false;
    }
}

RasterizerD3D12::ViewportState RasterizerD3D12::UpdateViewports(CommandStream* cmd) {
    std::array<D3D12_VIEWPORT, Maxwell::NumViewports> viewports{};
    const ViewportState state = ComputeViewports(viewports);
    cmd->RSSetViewports(static_cast<UINT>(viewports.size()), viewports.data());
    return state;
}

RasterizerD3D12::ViewportState RasterizerD3D12::ComputeViewports(
    std::array<D3D12_VIEWPORT, Maxwell::NumViewports>& viewports) const {
    const auto& regs = maxwell3d->regs;
    ViewportState state{};
    if (!regs.viewport_scale_offset_enabled) {
        // The game gives window coordinates and the shader maps them over the surface clip
        // (vk_rasterizer.cpp UpdateViewportsState): viewport_transform does not apply.
        const D3D12_VIEWPORT viewport{
            .TopLeftX = static_cast<float>(regs.surface_clip.x),
            .TopLeftY = static_cast<float>(regs.surface_clip.y),
            .Width = std::max(1.0f, static_cast<float>(regs.surface_clip.width)),
            .Height = std::max(1.0f, static_cast<float>(regs.surface_clip.height)),
            .MinDepth = 0.0f,
            .MaxDepth = 1.0f,
        };
        viewports.fill(viewport);
        if (regs.window_origin.mode == Maxwell::WindowOrigin::Mode::UpperLeft) {
            state.yz_flip_mask = (1u << Maxwell::NumViewports) - 1;
        }
        state.width = viewport.Width;
        state.height = viewport.Height;
        return state;
    }
    for (size_t index = 0; index < viewports.size(); ++index) {
        // Vulkan's viewport (vk_rasterizer.cpp GetViewportState), then D3D12's: a Vulkan viewport
        // of positive height maps NDC y = -1 to its top, a D3D12 one to its bottom, so those get
        // the shader's y-flip; negative heights (lower-left origin, NegativeY swizzle) are the
        // D3D12 orientation already and only need a positive height (as Dozen does).
        const auto& src = regs.viewport_transform[index];
        const float x = src.translate_x - src.scale_x;
        float width = src.scale_x * 2.0f;
        float y = src.translate_y - src.scale_y;
        float height = src.scale_y * 2.0f;
        if (regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft) {
            y += static_cast<f32>(regs.surface_clip.height);
            height = -height;
        }
        if (src.swizzle.y == Maxwell::ViewportSwizzle::NegativeY) {
            y += height;
            height = -height;
        }
        const float reduce_z = regs.depth_mode == Maxwell::DepthMode::MinusOneToOne ? 1.0f : 0.0f;
        float min_depth = std::clamp(src.translate_z - src.scale_z * reduce_z, 0.0f, 1.0f);
        float max_depth = std::clamp(src.translate_z + src.scale_z, 0.0f, 1.0f);
        if (width == 0.0f) {
            width = 1.0f;
        }
        if (height == 0.0f) {
            height = 1.0f;
        }
        D3D12_VIEWPORT& viewport = viewports[index];
        viewport.TopLeftX = width > 0.0f ? x : x + width;
        viewport.Width = std::abs(width);
        if (height > 0.0f) {
            state.yz_flip_mask |= 1u << index;
            viewport.TopLeftY = y;
            viewport.Height = height;
        } else {
            viewport.TopLeftY = y + height;
            viewport.Height = -height;
        }
        if (min_depth > max_depth) {
            // D3D12 wants MinDepth <= MaxDepth: swap them and flip z in the shader instead.
            state.yz_flip_mask |= 1u << (DXIL_SPIRV_Z_FLIP_SHIFT + index);
            std::swap(min_depth, max_depth);
        }
        viewport.MinDepth = min_depth;
        viewport.MaxDepth = max_depth;
        viewport.TopLeftX = std::clamp(viewport.TopLeftX, -32768.0f, 32767.0f);
        viewport.TopLeftY = std::clamp(viewport.TopLeftY, -32768.0f, 32767.0f);
        viewport.Width = std::min(viewport.Width, 32767.0f - viewport.TopLeftX);
        viewport.Height = std::min(viewport.Height, 32767.0f - viewport.TopLeftY);
    }
    state.width = viewports[0].Width;
    state.height = viewports[0].Height;
    return state;
}

void RasterizerD3D12::UpdateScissors(CommandStream* cmd) {
    std::array<D3D12_RECT, Maxwell::NumViewports> scissors{};
    if (const auto& regs = maxwell3d->regs; !regs.viewport_scale_offset_enabled) {
        const LONG width = std::max<LONG>(1, static_cast<LONG>(regs.surface_clip.width));
        const LONG height = std::max<LONG>(1, static_cast<LONG>(regs.surface_clip.height));
        const LONG x = static_cast<LONG>(regs.surface_clip.x);
        const LONG y = regs.window_origin.mode == Maxwell::WindowOrigin::Mode::UpperLeft
                           ? static_cast<LONG>(regs.surface_clip.y)
                           : 0;
        scissors.fill({x, y, x + width, y + height});
        cmd->RSSetScissorRects(static_cast<UINT>(scissors.size()), scissors.data());
        return;
    }
    for (size_t index = 0; index < scissors.size(); ++index) {
        scissors[index] = ScissorRect(index);
    }
    cmd->RSSetScissorRects(static_cast<UINT>(scissors.size()), scissors.data());
}

D3D12_RECT RasterizerD3D12::ScissorRect(size_t index) const {
    // vk_rasterizer.cpp GetScissorState; D3D12 always scissors, so a disabled test covers the
    // largest render target.
    constexpr LONG MAX_EXTENT = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    const auto& regs = maxwell3d->regs;
    const auto& src = regs.scissor_test[index];
    if (!src.enable) {
        return {0, 0, MAX_EXTENT, MAX_EXTENT};
    }
    const bool lower_left = regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft;
    const s32 clip_height = static_cast<s32>(regs.surface_clip.height);
    s32 min_y = lower_left ? clip_height - static_cast<s32>(src.max_y) : static_cast<s32>(src.min_y);
    s32 max_y = lower_left ? clip_height - static_cast<s32>(src.min_y) : static_cast<s32>(src.max_y);
    min_y = std::clamp<s32>(min_y, 0, MAX_EXTENT);
    max_y = std::clamp<s32>(max_y, min_y, MAX_EXTENT);
    const s32 min_x = std::clamp<s32>(static_cast<s32>(src.min_x), 0, MAX_EXTENT);
    const s32 max_x = std::clamp<s32>(static_cast<s32>(src.max_x), min_x, MAX_EXTENT);
    return {min_x, min_y, max_x, max_y};
}

} // namespace D3D12
