// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// A multisampled target and a plain texture over the same memory: they must be linked although the
// target's height is padded to whole blocks, and copying between them must keep every sample.
// Minecraft 1.26.70 presents its picture this way and was black without it.
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/renderer_d3d12/d3d12_blit_image.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/d3d12_shader_compiler.h"
#include "video_core/renderer_d3d12/d3d12_texture_cache.h"
#include "video_core/texture_cache/util.h"
#include <cstring>
#include <d3d12sdklayers.h>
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
          runtime{device, scheduler, staging, transfers, views, samplers, rtvs, dsvs},
          ring{device.Get(), scheduler, 65536}, sampler_heap{device.Get(), scheduler},
          blit_helper{device, scheduler, compiler, ring, sampler_heap, samplers} {
        Check(blit_helper.CanBlitMultisampled(), "no multisampled copy shaders");
        runtime.SetBlitHelper(&blit_helper);
        // Windows' optional Graphics Tools bring the debug layer; the bytes are checked without it.
        if (FAILED(device.Get()->QueryInterface(IID_PPV_ARGS(&messages)))) {
            std::cerr << "no debug layer on this PC: invalid copies are not reported\n";
        } else {
            messages->ClearStoredMessages();
        }
    }

    void Load(Image& image, const std::vector<u8>& bytes) {
        const auto copies = FullDownloadCopies(image.info);
        auto upload = runtime.UploadStagingBuffer(bytes.size());
        std::memcpy(upload.mapped_span.data(), bytes.data(), bytes.size());
        image.UploadMemory(upload, std::span{copies.data(), copies.size()});
        scheduler.Finish();
    }

    std::vector<u8> Read(Image& image) {
        const auto copies = FullDownloadCopies(image.info);
        auto readback = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
        image.DownloadMemory(readback, std::span{copies.data(), copies.size()});
        scheduler.Finish();
        const u8* const data = readback.mapped_span.data();
        return {data, data + image.unswizzled_size_bytes};
    }

    /// Fills a target of target_size samples from a texture of that size, then copies it into a
    /// plain texture of texture_size, both through the links the texture cache makes.
    void RoundTrip(const char* name, PixelFormat format, u32 samples, Extent3D target_size,
                   Extent3D texture_size) {
        const auto make = [&](u32 num_samples, Extent3D size) {
            ImageInfo info;
            info.format = format;
            info.type = ImageType::e2D;
            info.size = size;
            info.resources = {1, 1};
            info.block = {0, 4, 0};
            info.num_samples = num_samples;
            return info;
        };
        Image source{runtime, make(1, target_size), 0, 0};
        Image target{runtime, make(samples, target_size), 0, 0};
        Image texture{runtime, make(1, texture_size), 0, 0};
        Check(IsSubresource(texture.info, target, 0, AliasOptions(texture.info, target.info), false,
                            true),
              std::string{name} + ": the texture is not linked to the target");
        Check(!IsSubresource(texture.info, target, 0, RelaxedOptions::Size | RelaxedOptions::Format,
                             false, true),
              "linked without the sample option");
        Check(AddImageAlias(target, source, ImageId{1}, ImageId{2}), "source link");
        Check(AddImageAlias(target, texture, ImageId{1}, ImageId{3}), "texture link");

        std::vector<u8> contents(source.unswizzled_size_bytes);
        for (size_t i = 0; i < contents.size(); ++i) {
            contents[i] = static_cast<u8>((i * 131 + (i >> 8) * 17 + (i >> 16) * 7) % 251);
        }
        Load(source, contents);
        Load(texture, std::vector<u8>(texture.unswizzled_size_bytes));
        runtime.CopyImageMSAA(target, source, target.aliased_images[0].copies);
        runtime.CopyImageMSAA(texture, target, texture.aliased_images[0].copies);
        const std::vector<u8> result = Read(texture);

        const size_t pixel = VideoCore::Surface::BytesPerBlock(format);
        const size_t source_pitch = target_size.width * pixel;
        const size_t pitch = texture_size.width * pixel;
        for (u32 y = 0; y < texture_size.height; ++y) {
            Check(std::memcmp(result.data() + y * pitch, contents.data() + y * source_pitch,
                              pitch) == 0,
                  std::string{name} + ": wrong pixels in row " + std::to_string(y));
        }
        CheckDebugLayer(name);
        std::cerr << "  " << name << ": linked, every pixel right\n";
    }

    /// Pairs that must stay apart.
    void StaysApart() {
        const auto make = [](PixelFormat format, u32 num_samples, Extent3D size) {
            ImageInfo info;
            info.format = format;
            info.type = ImageType::e2D;
            info.size = size;
            info.resources = {1, 1};
            info.num_samples = num_samples;
            return info;
        };
        using enum PixelFormat;
        const auto shares = [](const ImageInfo& a, const ImageInfo& b) {
            return True(AliasOptions(a, b) & RelaxedOptions::Samples);
        };
        const ImageInfo target = make(A8B8G8R8_UNORM, 2, {128, 64, 1});
        Check(shares(target, make(A8B8G8R8_UNORM, 1, {128, 64, 1})), "same format");
        Check(!shares(target, make(R32_FLOAT, 1, {128, 64, 1})), "other format");
        Check(!shares(target, make(A8B8G8R8_UNORM, 4, {128, 64, 1})), "two sample counts");
        Check(!shares(target, make(A8B8G8R8_UNORM, 1, {127, 64, 1})), "part of a pixel");
        Check(!shares(make(D32_FLOAT, 2, {128, 64, 1}), make(D32_FLOAT, 1, {128, 64, 1})), "depth");
        std::cerr << "  other formats, depth and sample counts stay apart\n";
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

    Device device;
    Scheduler scheduler;
    StagingBufferPool staging;
    TransferBufferPool transfers;
    CpuDescriptorAllocator views;
    CpuDescriptorAllocator samplers;
    CpuDescriptorAllocator rtvs;
    CpuDescriptorAllocator dsvs;
    TextureCacheRuntime runtime;
    ShaderCompiler compiler;
    DescriptorRing ring;
    SamplerHeap sampler_heap;
    BlitImageHelper blit_helper;
    ComPtr<ID3D12InfoQueue> messages;
};

} // namespace

int main() try {
    Common::Log::Initialize();
    Settings::values.renderer_debug = true;
    Gate gate;
    std::cerr << "Multisampled alias gate\n";
    using enum PixelFormat;
    gate.StaysApart();
    gate.RoundTrip("Minecraft, 2 samples", A8B8G8R8_UNORM, 2, {3840, 1152, 1}, {3840, 1080, 1});
    gate.RoundTrip("4 samples", A8B8G8R8_UNORM, 4, {2560, 1536, 1}, {2560, 1440, 1});
    gate.RoundTrip("same size", A8B8G8R8_UNORM, 2, {512, 256, 1}, {512, 256, 1});
    std::cerr << "multisampled alias: PASS" << (gate.messages ? ", debug layer clean\n" : "\n");
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
}
