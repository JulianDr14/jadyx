// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/game/screenshot_gallery.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utility>

#include <wincodec.h>
#include <winrt/base.h>
#include <winrt/Windows.Storage.h>
#include <wrl/client.h>

namespace Jadyx {

namespace {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

constexpr UINT ThumbnailWidth = 480;
constexpr std::string_view Extension = ".png";
constexpr std::string_view Pattern = "jadyx_dddd-dd-dd_dd-dd-dd"; ///< 'd' after the prefix is a digit.
constexpr std::size_t PrefixLength = 6;

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

/// The server's workers never set up COM themselves.
struct ComScope {
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComScope() = default;
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    ~ComScope() {
        if (SUCCEEDED(result)) CoUninitialize();
    }
};

/// What was written to a memory stream.
std::optional<std::string> StreamBytes(IStream& stream) {
    STATSTG stat{};
    if (FAILED(stream.Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.HighPart != 0 || stat.cbSize.LowPart == 0 ||
        FAILED(stream.Seek({}, STREAM_SEEK_SET, nullptr)))
        return std::nullopt;
    std::string bytes(stat.cbSize.LowPart, '\0');
    ULONG read{};
    if (FAILED(stream.Read(bytes.data(), stat.cbSize.LowPart, &read)) || read != stat.cbSize.LowPart)
        return std::nullopt;
    return bytes;
}

std::optional<std::string> EncodeThumbnail(const fs::path& path) {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> source;
    UINT width{}, height{};
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                              &decoder)) ||
        FAILED(decoder->GetFrame(0, &source)) || FAILED(source->GetSize(&width, &height)) || width == 0 || height == 0)
        return std::nullopt;
    const UINT small_width = std::min(width, ThumbnailWidth);
    const UINT small_height =
        std::max(1U, static_cast<UINT>(static_cast<std::uint64_t>(height) * small_width / width));

    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> pixels;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> image;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(source.Get(), small_width, small_height, WICBitmapInterpolationModeFant)) ||
        FAILED(wic->CreateFormatConverter(&pixels)) ||
        FAILED(pixels->Initialize(scaler.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0,
                                  WICBitmapPaletteTypeCustom)) ||
        FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&image, nullptr)) || FAILED(image->Initialize(nullptr)) ||
        FAILED(image->SetSize(small_width, small_height)) || FAILED(image->SetPixelFormat(&format)) ||
        FAILED(image->WriteSource(pixels.Get(), nullptr)) || FAILED(image->Commit()) || FAILED(encoder->Commit()))
        return std::nullopt;
    return StreamBytes(*stream.Get());
}

/// The date in the name, then the "_N" of screenshots taken within one second.
std::pair<std::string_view, unsigned long> TakenAt(const std::string& name) {
    const std::string_view text{name};
    const bool numbered = text.size() > Pattern.size() + Extension.size();
    return {text.substr(0, Pattern.size()),
            numbered ? std::strtoul(name.c_str() + Pattern.size() + 1, nullptr, 10) : 1UL};
}

} // namespace

fs::path ScreenshotFolder() {
    return fs::path{std::wstring{winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()}} /
           L"jadyx" / L"captures";
}

bool IsScreenshotName(std::string_view name) {
    if (name.size() < Pattern.size() + Extension.size() || !name.ends_with(Extension)) return false;
    for (std::size_t i = 0; i < Pattern.size(); ++i) {
        const bool digit = i >= PrefixLength && Pattern[i] == 'd';
        if (digit ? !IsDigit(name[i]) : name[i] != Pattern[i]) return false;
    }
    const auto number = name.substr(Pattern.size(), name.size() - Pattern.size() - Extension.size());
    return number.empty() || (number.size() >= 2 && number.size() <= 7 && number.front() == '_' &&
                              std::ranges::all_of(number.substr(1), IsDigit));
}

ScreenshotGallery::ScreenshotGallery(fs::path folder_) : folder{std::move(folder_)} {}

std::vector<ScreenshotFile> ScreenshotGallery::List() const {
    std::vector<ScreenshotFile> files;
    std::error_code error;
    for (fs::directory_iterator it{folder, error}, end; !error && it != end; it.increment(error)) {
        // Compared wide first: a name outside ASCII is not ours, and converting it could throw.
        const std::wstring wide = it->path().filename().wstring();
        if (!std::ranges::all_of(wide, [](wchar_t c) { return c > 0 && c < 128; })) continue;
        std::string name;
        name.reserve(wide.size());
        for (const wchar_t c : wide) name.push_back(static_cast<char>(c));
        std::error_code ignored;
        if (!IsScreenshotName(name) || !it->is_regular_file(ignored)) continue;
        const auto bytes = it->file_size(ignored);
        if (!ignored) files.push_back({std::move(name), bytes});
    }
    std::ranges::sort(files, [](const auto& a, const auto& b) { return TakenAt(a.name) > TakenAt(b.name); });
    return files;
}

std::optional<std::string> ScreenshotGallery::Read(std::string_view name) const {
    if (!IsScreenshotName(name)) return std::nullopt;
    std::ifstream file{folder / name, std::ios::binary | std::ios::ate};
    const auto size = file ? static_cast<std::streamoff>(file.tellg()) : -1;
    if (size <= 0) return std::nullopt;
    std::string bytes(static_cast<std::size_t>(size), '\0');
    file.seekg(0);
    if (!file.read(bytes.data(), size)) return std::nullopt;
    return bytes;
}

std::optional<std::string> ScreenshotGallery::Thumbnail(std::string_view name) const {
    if (!IsScreenshotName(name)) return std::nullopt;
    const ComScope com;
    return EncodeThumbnail(folder / name);
}

std::string ScreenshotGallery::Remove(std::string_view name) const {
    if (!IsScreenshotName(name)) return "name";
    std::error_code error;
    const bool removed = fs::remove(folder / name, error);
    return error ? "disk" : removed ? "" : "missing";
}

} // namespace Jadyx
