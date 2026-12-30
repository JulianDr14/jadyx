// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include <d3d12.h>

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"

/// Maxwell primitive topology -> D3D12. A draw's topology must belong to the topology type its PSO
/// was built with: anything else is undefined, and hangs AMD GPUs some commands later. So the type
/// is decided once, by GraphicsPipeline (TopologyType), and draws derive theirs from it with
/// DrawTopology, which cannot return one of another type (see the static_assert below).
namespace D3D12::MaxwellToD3D12 {

/// Topology class for the PSO. Quads, fans and loops are rewritten as triangle or line lists
/// by the draw (phase 4.3), so they map to their list class here.
[[nodiscard]] constexpr D3D12_PRIMITIVE_TOPOLOGY_TYPE PrimitiveTopologyType(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology) noexcept {
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    switch (topology) {
    case Topology::Points:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case Topology::Lines:
    case Topology::LineLoop:
    case Topology::LineStrip:
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    case Topology::Patches:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    default:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

/// Topology for IASetPrimitiveTopology with a PSO of the given type, after the draw rewrote
/// emulated ones. Patches take the control point count. When the guest's topology is of another
/// type, the plain list of the PSO's: patches without tessellation stages are drawn as points.
[[nodiscard]] constexpr D3D_PRIMITIVE_TOPOLOGY DrawTopology(
    D3D12_PRIMITIVE_TOPOLOGY_TYPE pso_type,
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology, u32 patch_points) noexcept {
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    switch (pso_type) {
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:
        return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:
        switch (topology) {
        case Topology::LineStrip:
            return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        case Topology::LinesAdjacency:
            return D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
        case Topology::LineStripAdjacency:
            return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ;
        default:
            return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        }
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH:
        return static_cast<D3D_PRIMITIVE_TOPOLOGY>(
            D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST +
            static_cast<int>(std::clamp<u32>(patch_points, 1, 32)) - 1);
    default:
        switch (topology) {
        case Topology::TriangleStrip:
            return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        case Topology::TrianglesAdjacency:
            return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ;
        case Topology::TriangleStripAdjacency:
            return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
        default:
            return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }
    }
}

namespace Detail {

/// The PSO type D3D12 accepts a topology with.
constexpr D3D12_PRIMITIVE_TOPOLOGY_TYPE RequiredType(D3D_PRIMITIVE_TOPOLOGY topology) noexcept {
    switch (topology) {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    default:
        return topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
                       topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST
                   ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                   : D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
    }
}

/// Every PSO type with every guest topology and patch size, unknown and out of range ones too.
consteval bool DrawsMatchTheirPso() {
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    for (const auto type :
         {D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT, D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
          D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH}) {
        for (u32 topology = 0; topology <= static_cast<u32>(Topology::Patches) + 1; ++topology) {
            for (u32 points = 0; points <= 33; ++points) {
                if (RequiredType(DrawTopology(type, static_cast<Topology>(topology), points)) !=
                    type) {
                    return false;
                }
            }
        }
    }
    return true;
}
static_assert(DrawsMatchTheirPso(), "a draw topology its PSO does not accept hangs the GPU");

} // namespace Detail

} // namespace D3D12::MaxwellToD3D12
