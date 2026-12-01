// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/app/link_launch.h"

#include <cwctype>

#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>

#include "jadyx/storage/storage_path.h"
#include "jadyx/storage/utf8.h"
#include "jadyx/storage/uwp_rom_storage.h"

namespace Jadyx {
namespace {

constexpr size_t MaxGamePath = 1024;
constexpr size_t MaxReturnUri = 2048;

int HexValue(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

/// %XX escapes are UTF-8 bytes. '+' stays a plus: it is a legal file name character.
std::wstring PercentDecode(std::wstring_view text) {
    std::string bytes;
    std::wstring out;
    const auto flush = [&] {
        if (!bytes.empty()) out += Utf8ToUtf16(bytes);
        bytes.clear();
    };
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'%' && i + 2 < text.size()) {
            const int high = HexValue(text[i + 1]);
            const int low = HexValue(text[i + 2]);
            if (high >= 0 && low >= 0) {
                bytes += static_cast<char>(high * 16 + low);
                i += 2;
                continue;
            }
        }
        flush();
        out += text[i];
    }
    flush();
    return out;
}

std::wstring Lower(std::wstring_view text) {
    std::wstring out{text};
    for (auto& c : out) c = static_cast<wchar_t>(towlower(c));
    return out;
}

/// An app's link: an absolute URI whose scheme is not a web page, a file or Jadyx itself.
bool AcceptableReturnUri(const std::wstring& uri) {
    if (uri.empty() || uri.size() > MaxReturnUri) return false;
    const auto colon = uri.find(L':');
    if (colon == std::wstring::npos || colon == 0) return false;
    for (size_t i = 0; i < colon; ++i) {
        const wchar_t c = uri[i];
        const bool letter = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
        if (!letter && (i == 0 || !((c >= L'0' && c <= L'9') || c == L'+' || c == L'-' || c == L'.')))
            return false;
    }
    const std::wstring scheme = Lower(std::wstring_view{uri}.substr(0, colon));
    if (scheme.starts_with(L"jadyx") || scheme == L"http" || scheme == L"https" || scheme == L"file") return false;
    try {
        winrt::Windows::Foundation::Uri{uri};
    } catch (const winrt::hresult_error&) {
        return false;
    }
    return true;
}

} // namespace

std::optional<LaunchLink> ParseLaunchLink(std::wstring_view raw_uri) {
    const auto query_start = raw_uri.find(L'?');
    if (query_start == std::wstring_view::npos) return std::nullopt;
    std::wstring_view query = raw_uri.substr(query_start + 1);
    if (const auto fragment = query.find(L'#'); fragment != std::wstring_view::npos) query = query.substr(0, fragment);
    LaunchLink link;
    while (!query.empty()) {
        const auto amp = query.find(L'&');
        const std::wstring_view pair = query.substr(0, amp);
        query = amp == std::wstring_view::npos ? std::wstring_view{} : query.substr(amp + 1);
        const auto equals = pair.find(L'=');
        if (equals == std::wstring_view::npos) continue;
        const std::wstring key = Lower(PercentDecode(pair.substr(0, equals)));
        std::wstring value = PercentDecode(pair.substr(equals + 1));
        if (key == L"game" && link.game.empty()) link.game = std::move(value);
        else if (key == L"launchonexit" && link.on_exit.empty()) link.on_exit = std::move(value);
    }
    if (link.game.empty() || link.game.size() > MaxGamePath || link.game.find(L'\0') != std::wstring::npos)
        return std::nullopt;
    if (!AcceptableReturnUri(link.on_exit)) link.on_exit.clear();
    return link;
}

std::string LaunchPathForLink(const LaunchLink& link) {
    try {
        if (auto storage = StoragePathForHostPath(link.game)) return std::move(*storage);
    } catch (const winrt::hresult_error&) {
    }
    return Utf16ToUtf8(link.game);
}

bool SameLaunchPath(std::string_view a, std::string_view b) {
    if (a == b) return true;
    if (IsStoragePath(a) || IsStoragePath(b)) return false;
    const auto key = [](std::string_view utf8) {
        std::wstring text = Utf8ToUtf16(utf8);
        for (auto& c : text) c = c == L'/' ? L'\\' : static_cast<wchar_t>(towlower(c));
        return text;
    };
    return key(a) == key(b);
}

bool OpenReturnLink(const std::wstring& uri) {
    using namespace winrt::Windows::Foundation;
    using namespace winrt::Windows::UI::Core;
    try {
        // The UI thread is single-threaded: .get() would assert here, so pump until it is done.
        auto launch = winrt::Windows::System::Launcher::LaunchUriAsync(Uri{uri});
        const auto dispatcher = CoreWindow::GetForCurrentThread().Dispatcher();
        const ULONGLONG give_up = GetTickCount64() + 5'000;
        while (launch.Status() == AsyncStatus::Started && GetTickCount64() < give_up) {
            dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);
            ::Sleep(20);
        }
        return launch.Status() == AsyncStatus::Completed && launch.GetResults();
    } catch (const winrt::hresult_error&) {
        return false;
    }
}

} // namespace Jadyx
