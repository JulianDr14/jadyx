// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/ui/ui_fonts.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

#include <dwrite_3.h>
#include <wrl/client.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Storage.h>

namespace Jadyx {
using Microsoft::WRL::ComPtr;

namespace {

ComPtr<IDWriteFontCollection> LoadInter(IDWriteFactory* write) {
    ComPtr<IDWriteFactory5> factory;
    if (FAILED(write->QueryInterface(IID_PPV_ARGS(&factory)))) return {};
    std::filesystem::path root;
    try {
        root = std::filesystem::path{winrt::Windows::ApplicationModel::Package::Current()
                                         .InstalledLocation().Path().c_str()} / L"Assets" / L"Fonts";
    } catch (const winrt::hresult_error&) {
        return {}; // Not packaged (PC tests).
    }
    ComPtr<IDWriteFontSetBuilder1> builder;
    if (FAILED(factory->CreateFontSetBuilder(&builder))) return {};
    // The files go to memory first. DirectWrite reads a font file again whenever it lays out a text,
    // and the console refuses such a read now and then: the text then came out in the system's font,
    // and its layout and width stayed cached (a name measured in one font and cut in the other).
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    if (FAILED(factory->CreateInMemoryFontFileLoader(&loader)) ||
        FAILED(factory->RegisterFontFileLoader(loader.Get())))
        return {};
    for (const wchar_t* name : {L"Inter-Regular.ttf", L"Inter-Medium.ttf", L"Inter-SemiBold.ttf",
                                L"Inter-Bold.ttf"}) {
        std::ifstream stream{root / name, std::ios::binary};
        const std::vector<char> data{std::istreambuf_iterator<char>{stream}, {}};
        if (data.empty()) return {};
        ComPtr<IDWriteFontFile> file;
        // No owner object: the loader keeps a copy of its own.
        if (FAILED(loader->CreateInMemoryFontFileReference(factory.Get(), data.data(),
                                                           static_cast<UINT32>(data.size()), nullptr, &file)) ||
            FAILED(builder->AddFontFile(file.Get())))
            return {};
    }
    ComPtr<IDWriteFontSet> set;
    ComPtr<IDWriteFontCollection1> collection;
    if (FAILED(builder->CreateFontSet(&set)) ||
        FAILED(factory->CreateFontCollectionFromFontSet(set.Get(), &collection)))
        return {};
    UINT32 index{};
    BOOL exists{};
    if (FAILED(collection->FindFamilyName(L"Inter", &index, &exists)) || !exists) return {};
    return collection;
}

} // Anonymous namespace

InterfaceTypeface InterfaceFonts(IDWriteFactory* write) {
    static std::once_flag once;
    static ComPtr<IDWriteFontCollection> inter;
    std::call_once(once, [&] { inter = LoadInter(write); });
    if (inter) return {inter.Get(), L"Inter"};
    return {nullptr, L"Segoe UI"};
}

} // namespace Jadyx
