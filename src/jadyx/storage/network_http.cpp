// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/network_backend.h"

// Web folders: WebDAV (Nextcloud, Synology, QNAP, rclone...), a web server's plain directory
// listing, or the address of one file. Reads are HTTP ranges.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <set>
#include <sstream>

#include <windows.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Security.Credentials.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.Web.Http.h>

#include "jadyx/library/game_library.h"

namespace Jadyx {
namespace {
using namespace winrt::Windows::Web::Http;
using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Foundation::Uri;
using Kind = NetworkStorageError::Kind;
constexpr auto Patience = std::chrono::seconds{12};
constexpr std::uint32_t MaxListing = 16u << 20;

template <typename Operation>
auto Wait(const Operation& operation) {
    if (operation.wait_for(Patience) == AsyncStatus::Started) {
        operation.Cancel();
        throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    }
    return operation.GetResults();
}

std::string Encode(std::string_view relative) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : relative) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}
std::string Decode(std::string_view text) {
    const auto digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
            out += static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}
/// "Wed, 24 Dec 2026 10:00:00 GMT"; 0 when it is anything else.
std::int64_t ParseTime(const std::string& text) {
    std::istringstream in{text};
    in.imbue(std::locale::classic());
    std::chrono::sys_seconds time;
    in >> std::chrono::parse("%a, %d %b %Y %H:%M:%S", time);
    return in.fail() ? 0 : time.time_since_epoch().count();
}
/// A changed file has another date, size or tag. Never 0.
std::uint64_t Stamp(std::int64_t time, std::uint64_t size, const std::string& tag) {
    return (std::hash<std::string>{}(tag) ^ (static_cast<std::uint64_t>(time) * 1'000'003ull) ^ (size << 1)) | 1;
}

class HttpConnection final : public NetworkConnection {
public:
    explicit HttpConnection(const NetworkAddress& address_)
        : address{address_}, base{winrt::to_hstring(address_.address)} {
        Filters::HttpBaseProtocolFilter filter;
        filter.AllowUI(false);
        filter.CacheControl().ReadBehavior(Filters::HttpCacheReadBehavior::NoCache);
        filter.CacheControl().WriteBehavior(Filters::HttpCacheWriteBehavior::NoCache);
        if (!address.user.empty()) {
            filter.ServerCredential({L"jadyx", winrt::to_hstring(address.user), winrt::to_hstring(address.password)});
            filter.AllowAutoRedirect(false); // Never hand the password to another server.
        }
        client = HttpClient{filter};
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Jadyx/1.0");
        const auto name = Decode(winrt::to_string(base.Path()));
        const auto dot = name.rfind('.');
        std::string extension = dot == std::string::npos ? std::string{} : name.substr(dot);
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (IsGameExtension(extension)) single = name.substr(name.rfind('/') + 1);
    }

    std::vector<NetworkItem> List(const std::string& relative) override {
        return Guard([&]() -> std::vector<NetworkItem> {
            if (!single.empty()) {
                auto item = Find(single);
                if (!item) throw NetworkError(Kind::Missing, address);
                return {std::move(*item)};
            }
            const Uri folder = At(relative, true);
            HttpRequestMessage request{HttpMethod{L"PROPFIND"}, folder};
            request.Headers().Insert(L"Depth", L"1");
            request.Content(HttpStringContent{
                L"<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:prop><d:resourcetype/>"
                L"<d:getcontentlength/><d:getlastmodified/></d:prop></d:propfind>",
                winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8, L"application/xml"});
            const auto answer = Send(request);
            if (answer.StatusCode() == HttpStatusCode::MultiStatus) return FromDav(Text(answer), folder);
            if (answer.StatusCode() == HttpStatusCode::Unauthorized) throw NetworkError(Kind::Refused, address, "401");
            // Not a WebDAV server: read the listing page it shows a browser.
            const auto page = Send({HttpMethod::Get(), folder});
            Check(page);
            return FromPage(Text(page), folder);
        });
    }

    std::optional<NetworkItem> Find(const std::string& relative) override {
        return Guard([&]() -> std::optional<NetworkItem> {
            const auto slash = relative.rfind('/');
            const std::string name = slash == std::string::npos ? relative : relative.substr(slash + 1);
            if (relative.empty()) {
                List({});
                return NetworkItem{address.Name(), true};
            }
            const auto answer = Send({HttpMethod::Head(), At(relative, false)});
            const auto status = answer.StatusCode();
            if (status == HttpStatusCode::NotFound || status == HttpStatusCode::Gone) return std::nullopt;
            // Servers answer a folder with a redirect to "folder/" or with a page.
            if (status == HttpStatusCode::MovedPermanently || status == HttpStatusCode::Found ||
                status == HttpStatusCode::PermanentRedirect || status == HttpStatusCode::TemporaryRedirect)
                return NetworkItem{name, true};
            Check(answer);
            if (winrt::to_string(answer.RequestMessage().RequestUri().Path()).ends_with('/'))
                return NetworkItem{name, true};
            const auto length = answer.Content().Headers().ContentLength();
            if (!length) return NetworkItem{name, true};
            NetworkItem item{name, false, length.Value()};
            if (const auto changed = answer.Content().Headers().LastModified())
                item.time = winrt::clock::to_time_t(changed.Value());
            item.stamp = Stamp(item.time, item.size, winrt::to_string(answer.Headers().TryLookup(L"ETag").value_or(L"")));
            return item;
        });
    }

    void Read(const std::string& relative, std::uint64_t offset, std::uint8_t* data, std::size_t size) override {
        Guard([&] {
            HttpRequestMessage request{HttpMethod::Get(), At(relative, false)};
            request.Headers().Insert(L"Range", winrt::to_hstring("bytes=" + std::to_string(offset) + "-" +
                                                                 std::to_string(offset + size - 1)));
            const auto answer = Send(request);
            if (answer.StatusCode() == HttpStatusCode::Ok) throw NetworkError(Kind::NoRanges, address);
            Check(answer);
            if (answer.StatusCode() != HttpStatusCode::PartialContent) throw NetworkError(Kind::NoRanges, address);
            const auto stream = Wait(answer.Content().ReadAsInputStreamAsync());
            winrt::Windows::Storage::Streams::Buffer buffer{static_cast<std::uint32_t>(std::min<std::size_t>(size, 1u << 20))};
            while (size != 0) {
                const auto part = Wait(stream.ReadAsync(buffer, static_cast<std::uint32_t>(std::min<std::size_t>(size, buffer.Capacity())),
                                                        winrt::Windows::Storage::Streams::InputStreamOptions::Partial));
                if (part.Length() == 0 || part.Length() > size) throw NetworkError(Kind::Unreachable, address, "short answer");
                std::memcpy(data, part.data(), part.Length());
                data += part.Length();
                size -= part.Length();
            }
        });
    }

private:
    template <typename Work>
    auto Guard(Work&& work) -> decltype(work()) {
        try {
            return work();
        } catch (const winrt::hresult_error& e) {
            throw NetworkError(Kind::Unreachable, address, winrt::to_string(e.message()));
        }
    }
    HttpResponseMessage Send(const HttpRequestMessage& request) {
        return Wait(client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead));
    }
    void Check(const HttpResponseMessage& answer) const {
        const auto status = static_cast<int>(answer.StatusCode());
        if (status >= 200 && status < 300) return;
        const std::string detail = "HTTP " + std::to_string(status);
        throw NetworkError(status == 401 || status == 403 || status == 407 ? Kind::Refused :
                           status == 404 || status == 410 ? Kind::Missing : Kind::Other, address, detail);
    }
    std::string Text(const HttpResponseMessage& answer) const {
        const auto stream = Wait(answer.Content().ReadAsInputStreamAsync());
        winrt::Windows::Storage::Streams::Buffer buffer{256 * 1024};
        std::string text;
        for (;;) {
            const auto part = Wait(stream.ReadAsync(buffer, buffer.Capacity(), winrt::Windows::Storage::Streams::InputStreamOptions::Partial));
            if (part.Length() == 0) return text;
            text.append(reinterpret_cast<const char*>(part.data()), part.Length());
            if (text.size() > MaxListing) throw NetworkError(Kind::Other, address, "the folder's list is too long");
        }
    }
    [[nodiscard]] Uri At(const std::string& relative, bool folder) const {
        if (!single.empty() || relative.empty()) return base;
        return Uri{winrt::to_hstring(address.address + Encode(relative) + (folder ? "/" : ""))};
    }
    /// The name a link inside `folder` gives; empty when it leads elsewhere.
    static std::string NameOf(const Uri& folder, const winrt::hstring& link, bool& is_folder) {
        const Uri target = folder.CombineUri(link);
        if (_wcsicmp(target.Host().c_str(), folder.Host().c_str()) != 0) return {};
        std::string name = Decode(winrt::to_string(target.Path()));
        const std::string parent = Decode(winrt::to_string(folder.Path()));
        if (!name.starts_with(parent) || name.size() == parent.size()) return {};
        name.erase(0, parent.size());
        is_folder = name.ends_with('/');
        if (is_folder) name.pop_back();
        return name.empty() || name.find('/') != std::string::npos ? std::string{} : name;
    }
    std::vector<NetworkItem> FromDav(const std::string& text, const Uri& folder) const {
        winrt::Windows::Data::Xml::Dom::XmlDocument document;
        document.LoadXml(winrt::to_hstring(text));
        // Servers pick their own prefix for DAV: (d:, D:, lp1:...).
        const auto value = [](const auto& node, const wchar_t* path) {
            const auto found = node.SelectSingleNode(path);
            return found ? winrt::to_string(found.InnerText()) : std::string{};
        };
        std::vector<NetworkItem> result;
        for (const auto& node : document.SelectNodes(L"//*[local-name()='response']")) {
            NetworkItem item;
            item.name = NameOf(folder, winrt::to_hstring(value(node, L"*[local-name()='href']")), item.folder);
            if (item.name.empty()) continue; // The folder itself.
            item.folder |= node.SelectSingleNode(L".//*[local-name()='collection']") != nullptr;
            const auto size = value(node, L".//*[local-name()='getcontentlength']");
            item.size = std::strtoull(size.c_str(), nullptr, 10);
            item.time = ParseTime(value(node, L".//*[local-name()='getlastmodified']"));
            item.stamp = Stamp(item.time, item.size, {});
            result.push_back(std::move(item));
        }
        return result;
    }
    static std::vector<NetworkItem> FromPage(const std::string& page, const Uri& folder) {
        std::vector<NetworkItem> result;
        std::set<std::string> seen;
        std::string lower = page;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (std::size_t at = 0; (at = lower.find("href=", at)) != std::string::npos;) {
            at += 5;
            if (at >= page.size() || (page[at] != '"' && page[at] != '\'')) continue;
            const auto end = page.find(page[at], at + 1);
            if (end == std::string::npos) break;
            std::string link = page.substr(at + 1, end - at - 1);
            at = end;
            for (std::size_t amp; (amp = link.find("&amp;")) != std::string::npos;) link.erase(amp + 1, 4);
            if (link.empty() || link[0] == '?' || link[0] == '#') continue; // The listing's own sort links.
            try {
                NetworkItem item;
                item.name = NameOf(folder, winrt::to_hstring(link), item.folder);
                if (item.name.empty() || !seen.insert(item.name).second) continue;
                item.stamp = 1;
                result.push_back(std::move(item));
            } catch (const winrt::hresult_error&) {} // mailto:, javascript: and the like.
        }
        return result;
    }

    NetworkAddress address;
    Uri base;
    HttpClient client{nullptr};
    std::string single; ///< The file's name when the address is one file.
};
} // namespace

std::unique_ptr<NetworkConnection> ConnectHttp(const NetworkAddress& address) {
    try {
        return std::make_unique<HttpConnection>(address);
    } catch (const winrt::hresult_error& e) {
        throw NetworkError(Kind::Other, address, winrt::to_string(e.message()));
    }
}
} // namespace Jadyx
