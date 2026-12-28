// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Downloads images whose small levels need tight rows and checks every byte, that the debug layer
// sees no invalid copy, and that many downloads in one submission do not take a buffer per
// subresource (a cube array of 192 layers and 7 levels took over a thousand each).
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/d3d12_texture_cache.h"
#include "video_core/texture_cache/util.h"
#include <cstring>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace D3D12;
using namespace VideoCommon;
using VideoCore::Surface::PixelFormat;

namespace {

void Check(bool condition, const std::string& what) {
    if (!condition) {
        throw std::runtime_error(what);
    }
}

class Gate {
public:
    Gate()
        : scheduler{device}, staging{device, scheduler}, transfers{device, scheduler},
          views{device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV},
          samplers{device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER},
          rtvs{device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV},
          dsvs{device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV},
          runtime{device, scheduler, staging, transfers, views, samplers, rtvs, dsvs} {
        // Windows' optional Graphics Tools bring the debug layer; the bytes are checked without it.
        if (FAILED(device.Get()->QueryInterface(IID_PPV_ARGS(&messages)))) {
            std::cerr << "no debug layer on this PC: invalid copies are not reported\n";
        } else {
            messages->ClearStoredMessages();
        }
        ComPtr<IDXGIFactory4> factory;
        ThrowIfFailed(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
        ThrowIfFailed(factory->EnumAdapterByLuid(device.Get()->GetAdapterLuid(),
                                                 IID_PPV_ARGS(&adapter)),
                      "adapter");
    }

    u64 LocalMemory() const {
        DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        ThrowIfFailed(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory),
                      "video memory");
        return memory.CurrentUsage;
    }

    void Download(const char* name, PixelFormat format, ImageType type, Extent3D size,
                  SubresourceExtent resources, u32 repeats, u64 max_growth) {
        ImageInfo info;
        info.format = format;
        info.type = type;
        info.size = size;
        info.resources = resources;
        Image image{runtime, info, 0, 0};
        const auto copies = FullDownloadCopies(info);
        const u64 bytes = image.unswizzled_size_bytes;
        std::vector<u8> contents(bytes);
        for (u64 i = 0; i < bytes; ++i) {
            contents[i] = static_cast<u8>((i * 131 + (i >> 8) * 17 + (i >> 16) * 7) % 113);
        }
        auto upload = runtime.UploadStagingBuffer(bytes);
        std::memcpy(upload.mapped_span.data(), contents.data(), bytes);
        image.UploadMemory(upload, std::span{copies.data(), copies.size()});
        scheduler.Finish();

        const u64 stride = (bytes + 63) & ~u64{63};
        auto readback = runtime.DownloadStagingBuffer(stride * repeats);
        const u64 before = LocalMemory();
        for (u32 i = 0; i < repeats; ++i) {
            image.DownloadMemory(readback, std::span{copies.data(), copies.size()});
            readback.offset += stride;
        }
        const u64 after = LocalMemory();
        const u64 growth = after > before ? after - before : 0;
        scheduler.Finish();
        for (u32 i = 0; i < repeats; ++i) {
            Check(std::memcmp(readback.mapped_span.data() + i * stride, contents.data(), bytes) == 0,
                  std::string{name} + ": wrong bytes in download " + std::to_string(i));
        }
        CheckDebugLayer(name);
        std::cerr << "  " << name << ": bytes ok, " << (growth >> 20) << " MiB of copy buffers\n";
        if (growth > max_growth) {
            std::cerr << "    more than " << (max_growth >> 20) << " MiB\n";
            over_budget = true;
        }
    }

    void CheckDebugLayer(const char* name) {
        if (!messages) {
            return;
        }
        bool clean = true;
        for (u64 i = 0; i < messages->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
            SIZE_T size{};
            messages->GetMessage(i, nullptr, &size);
            std::vector<u8> storage(size);
            auto* const message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            messages->GetMessage(i, message, &size);
            if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::cerr << message->pDescription << '\n';
                clean = false;
            }
        }
        messages->ClearStoredMessages();
        Check(clean, std::string{name} + ": debug layer error");
    }

    bool over_budget{};
    Device device;
    Scheduler scheduler;
    StagingBufferPool staging;
    TransferBufferPool transfers;
    CpuDescriptorAllocator views;
    CpuDescriptorAllocator samplers;
    CpuDescriptorAllocator rtvs;
    CpuDescriptorAllocator dsvs;
    TextureCacheRuntime runtime;
    ComPtr<ID3D12InfoQueue> messages;
    ComPtr<IDXGIAdapter3> adapter;
};

} // namespace

int main() try {
    Common::Log::Initialize();
    Settings::values.renderer_debug = true;
    Gate gate;
    std::cerr << "Image download gate\n";
    constexpr u64 MiB = 1ULL << 20;
    using enum PixelFormat;
    gate.Download("one level, aligned rows", A8B8G8R8_UNORM, ImageType::e2D, {64, 64, 1}, {1, 1}, 1, 16 * MiB);
    gate.Download("one level, tight rows", A8B8G8R8_UNORM, ImageType::e2D, {37, 21, 1}, {1, 1}, 1, 16 * MiB);
    gate.Download("mip chain", R16G16B16A16_FLOAT, ImageType::e2D, {100, 60, 1}, {7, 1}, 1, 16 * MiB);
    gate.Download("array of blocks", BC1_RGBA_UNORM, ImageType::e2D, {64, 64, 1}, {5, 6}, 1, 16 * MiB);
    gate.Download("volume", R8_UNORM, ImageType::e3D, {20, 12, 9}, {3, 1}, 1, 16 * MiB);
    gate.Download("cube array", B10G11R11_FLOAT, ImageType::e2D, {64, 64, 1}, {7, 192}, 1, 16 * MiB);
    gate.Download("cube array, 18 times", B10G11R11_FLOAT, ImageType::e2D, {64, 64, 1}, {7, 192}, 18, 128 * MiB);
    if (gate.over_budget) {
        throw std::runtime_error("too much memory for copy buffers");
    }
    std::cerr << "image download: bytes and memory PASS" << (gate.messages ? ", debug layer clean\n" : "\n");
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
}
