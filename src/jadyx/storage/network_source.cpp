// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/network_source.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include <windows.h>
#include <objbase.h>
#include <nlohmann/json.hpp>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Security.Credentials.h>

#include "common/fs/path_util.h"
#include "common/host_stalls.h"
#include "common/logging.h"
#include "core/file_sys/vfs/vfs.h"
#include "jadyx/i18n/localization.h"
#include "jadyx/storage/atomic_file.h"
#include "jadyx/storage/network_backend.h"
#include "jadyx/storage/storage_path.h"

namespace Jadyx {
namespace {
using Clock = std::chrono::steady_clock;
using Kind = NetworkStorageError::Kind;
using T = I18n::Text;
constexpr std::size_t MaxSources = 16;
constexpr std::size_t MaxConnections = 4; ///< Per folder: a game reads from several threads.
constexpr auto RestAfterFailure = std::chrono::seconds{10};
constexpr auto ReadPatience = std::chrono::seconds{25}; ///< A NAS waking up, or Wi-Fi after a resume.
constexpr std::size_t Chunk = 256 * 1024;
constexpr std::size_t MaxChunks = 96;  ///< 24 MiB per open file.
constexpr std::size_t MaxRun = 8;      ///< 2 MiB per request.
constexpr const wchar_t* VaultResource = L"Jadyx network folder";

void EnsureApartment() {
    struct Apartment {
        Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
        ~Apartment() { winrt::uninit_apartment(); }
    };
    thread_local Apartment apartment;
}
std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}
/// Whether `host` is on the player's own network, where a password may travel without encryption.
bool IsLocalHost(std::string host) {
    host = Lower(host.substr(0, host.rfind(':')));
    if (host.find('.') == std::string::npos) return true;
    for (const auto* suffix : {".local", ".lan", ".home", ".internal", ".home.arpa"})
        if (host.ends_with(suffix)) return true;
    unsigned a{}, b{}, c{}, d{};
    char rest{};
    if (sscanf_s(host.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &rest, 1u) != 4) return false;
    return a == 10 || a == 127 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168) || (a == 169 && b == 254);
}

// --- Saved folders -------------------------------------------------------------------------------

struct Saved {
    std::string token, address, user;
};
std::mutex saved_mutex;
std::filesystem::path SavedPath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "network_folders.json";
}
std::vector<Saved> LoadSaved() {
    std::vector<Saved> result;
    const auto text = ReadWholeFile(SavedPath());
    if (!text) return result;
    const auto json = nlohmann::json::parse(*text, nullptr, false);
    if (!json.is_array()) return result;
    for (const auto& item : json) {
        if (!item.is_object()) continue;
        Saved saved{item.value("token", ""), item.value("address", ""), item.value("user", "")};
        if (IsNetworkToken(saved.token) && ParseStoragePath(MakeStoragePath(saved.token)) &&
            ParseNetworkAddress(saved.address) && result.size() < MaxSources)
            result.push_back(std::move(saved));
    }
    return result;
}
bool StoreSaved(const std::vector<Saved>& all) {
    auto json = nlohmann::json::array();
    for (const auto& saved : all) json.push_back({{"token", saved.token}, {"address", saved.address}, {"user", saved.user}});
    return WriteFileAtomically(SavedPath(), json.dump(1));
}
void ForgetPassword(std::string_view token) {
    try {
        winrt::Windows::Security::Credentials::PasswordVault vault;
        vault.Remove(vault.Retrieve(VaultResource, winrt::to_hstring(token)));
    } catch (...) {} // None saved.
}
std::string LoadPassword(std::string_view token) {
    try {
        winrt::Windows::Security::Credentials::PasswordVault vault;
        auto credential = vault.Retrieve(VaultResource, winrt::to_hstring(token));
        credential.RetrievePassword();
        return winrt::to_string(credential.Password());
    } catch (...) { return {}; }
}
bool SavePassword(std::string_view token, const std::string& password) {
    ForgetPassword(token);
    if (password.empty()) return true;
    try {
        winrt::Windows::Security::Credentials::PasswordVault{}.Add(
            {VaultResource, winrt::to_hstring(token), winrt::to_hstring(password)});
        return true;
    } catch (...) { return false; }
}
std::string NewToken() {
    GUID guid{};
    winrt::check_hresult(CoCreateGuid(&guid));
    static constexpr char hex[] = "0123456789abcdef";
    std::string token{NetworkTokenPrefix};
    const auto* const bytes = reinterpret_cast<const unsigned char*>(&guid);
    for (std::size_t i = 0; i < sizeof(guid); ++i) { token += hex[bytes[i] >> 4]; token += hex[bytes[i] & 15]; }
    return token;
}

// --- Connections ---------------------------------------------------------------------------------

/// A folder's connections, shared by every file open in it.
class Remote {
public:
    explicit Remote(NetworkAddress address_) : address{std::move(address_)} {}

    /// Runs `work(connection)`. A connection that went stale while idle (the console slept, the
    /// server closed it) is replaced once without anyone noticing.
    template <typename Work>
    auto Run(bool patient, Work&& work) {
        for (;;) {
            bool fresh = false;
            auto connection = Take(patient, fresh);
            try {
                auto result = work(*connection);
                Give(std::move(connection));
                return result;
            } catch (const NetworkStorageError& e) {
                if (e.kind != Kind::Unreachable && e.kind != Kind::Other) {
                    Give(std::move(connection)); // It answered: the connection is fine.
                    throw;
                }
                connection.reset();
                Drop();
                if (fresh) {
                    Rest(e); // A web folder "connects" with its first request.
                    throw;
                }
            } catch (...) {
                connection.reset();
                Drop();
                throw;
            }
        }
    }
    const NetworkAddress address;

private:
    std::unique_ptr<NetworkConnection> Take(bool patient, bool& fresh) {
        {
            std::unique_lock lock{mutex};
            freed.wait(lock, [&] { return used < MaxConnections; });
            if (!idle.empty()) {
                auto connection = std::move(idle.back());
                idle.pop_back();
                ++used;
                return connection;
            }
            // A folder that is offline must not cost its timeout again for each of its games.
            if (!patient && last_error && Clock::now() < rest_until) throw NetworkStorageError{*last_error};
            ++used;
        }
        fresh = true;
        try {
            return address.kind == NetworkAddress::Kind::Smb ? ConnectSmb(address) : ConnectHttp(address);
        } catch (const NetworkStorageError& e) {
            {
                std::scoped_lock lock{mutex};
                --used;
            }
            Rest(e);
            freed.notify_one();
            throw;
        }
    }
    void Give(std::unique_ptr<NetworkConnection> connection) {
        {
            std::scoped_lock lock{mutex};
            --used;
            last_error.reset();
            idle.push_back(std::move(connection));
        }
        freed.notify_one();
    }
    void Rest(const NetworkStorageError& e) {
        std::scoped_lock lock{mutex};
        last_error = e;
        rest_until = Clock::now() + RestAfterFailure;
    }
    void Drop() {
        std::vector<std::unique_ptr<NetworkConnection>> stale;
        {
            std::scoped_lock lock{mutex};
            --used;
            stale.swap(idle); // What broke one of them broke the others too.
        }
        freed.notify_one();
    }
    std::mutex mutex;
    std::condition_variable freed;
    std::vector<std::unique_ptr<NetworkConnection>> idle;
    std::size_t used{};
    std::optional<NetworkStorageError> last_error;
    Clock::time_point rest_until{};
};

std::mutex remotes_mutex;
std::map<std::string, std::shared_ptr<Remote>, std::less<>> remotes;

std::shared_ptr<Remote> FindRemote(std::string_view token) {
    EnsureApartment();
    std::scoped_lock lock{remotes_mutex};
    if (const auto found = remotes.find(token); found != remotes.end()) return found->second;
    std::vector<Saved> all;
    {
        std::scoped_lock saved_lock{saved_mutex};
        all = LoadSaved();
    }
    const auto saved = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return s.token == token; });
    if (saved == all.end()) return nullptr;
    auto address = *ParseNetworkAddress(saved->address);
    address.user = saved->user;
    address.password = LoadPassword(token);
    return remotes.emplace(std::string{token}, std::make_shared<Remote>(std::move(address))).first->second;
}
std::shared_ptr<Remote> RequireRemote(std::string_view token) {
    auto remote = FindRemote(token);
    if (!remote) throw NetworkStorageError{Kind::Missing, I18n::ToUtf8(I18n::Tr(T::GameOpenFailed))};
    return remote;
}

// --- Files ---------------------------------------------------------------------------------------

/// Reads whole chunks and keeps the recent ones: games ask for a few KiB at a time, and a request
/// costs the same trip to the server whatever its size. A reader that goes straight ahead gets the
/// next chunks fetched before it asks.
class NetworkFile final : public FileSys::VfsFile {
public:
    NetworkFile(std::shared_ptr<Remote> remote_, std::string token_, std::string relative_, NetworkItem item)
        : remote{std::move(remote_)}, token{std::move(token_)}, relative{std::move(relative_)}, name{std::move(item.name)},
          size{static_cast<std::size_t>(item.size)} {}
    ~NetworkFile() override {
        ahead.request_stop();
        wanted.notify_all();
        if (ahead.joinable()) ahead.join();
    }
    std::string GetName() const override { return name; }
    std::string GetFullPath() const override { return MakeStoragePath(token, relative); }
    std::size_t GetSize() const override { return size; }
    FileSys::VirtualDir GetContainingDirectory() const override {
        const auto slash = relative.rfind('/');
        return OpenNetworkFolder(token, slash == std::string::npos ? "" : relative.substr(0, slash));
    }
    bool IsReadable() const override { return true; }
    bool IsWritable() const override { return false; }
    bool Resize(std::size_t) override { return false; }
    bool Rename(std::string_view) override { return false; }
    std::size_t Write(const u8*, std::size_t, std::size_t) override { return 0; }

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (offset >= size || length == 0 || !data) return 0;
        length = std::min(length, size - offset);
        const Common::HostStalls::FileReadTimer timer;
        const std::size_t first = offset / Chunk, last = (offset + length - 1) / Chunk;
        std::size_t done = 0;
        std::unique_lock lock{mutex};
        for (std::size_t index = first; index <= last;) {
            const auto found = chunks.find(index);
            if (found == chunks.end()) {
                std::size_t count = 1;
                while (count < MaxRun && index + count <= last && !chunks.contains(index + count)) ++count;
                if (!Fetch(lock, index, count, true)) {
                    ReportStorageReadFailure();
                    timer.Done(done);
                    return done;
                }
                continue;
            }
            if (!found->second.ready) {
                arrived.wait(lock);
                continue;
            }
            const std::size_t inside = (offset + done) % Chunk;
            const std::size_t count = std::min(length - done, found->second.bytes.size() - inside);
            std::memcpy(data + done, found->second.bytes.data() + inside, count);
            found->second.used = ++turn;
            done += count;
            ++index;
        }
        LookAhead(first, last);
        timer.Done(done);
        return done;
    }

private:
    struct Entry {
        std::vector<u8> bytes;
        std::uint64_t used{};
        bool ready{};
    };
    struct Reader {
        std::size_t next{};
        unsigned run{};
        std::uint64_t used{};
    };

    /// Called and returns with the lock held; the network is waited for without it.
    bool Fetch(std::unique_lock<std::mutex>& lock, std::size_t index, std::size_t count, bool patient) const {
        for (std::size_t i = 0; i < count; ++i) chunks[index + i];
        lock.unlock();
        // The game waits for a lost folder once; what it still reads while it closes fails at once.
        if (lost) patient = false;
        const std::size_t start = index * Chunk;
        std::vector<u8> bytes;
        bool read = false;
        const auto until = Clock::now() + ReadPatience;
        auto pause = std::chrono::milliseconds{250};
        for (bool warned = false;;) {
            const auto failed = [&](const std::exception& e, bool final) {
                if (patient && !warned) LOG_WARNING(Frontend, "Network folder: read failed, trying again: {}", e.what());
                warned = true;
                return !patient || final || Clock::now() >= until;
            };
            try {
                EnsureApartment();
                bytes.resize(std::min(count * Chunk, size - start));
                remote->Run(patient, [&](NetworkConnection& connection) {
                    connection.Read(relative, start, bytes.data(), bytes.size());
                    return true;
                });
                if (warned) LOG_INFO(Frontend, "Network folder: {} is back", remote->address.Name());
                read = true;
                lost = false;
                break;
            } catch (const NetworkStorageError& e) {
                if (failed(e, e.kind == Kind::NoRanges)) break;
            } catch (const std::exception& e) {
                if (failed(e, false)) break;
            }
            std::this_thread::sleep_for(pause);
            pause = std::min(pause * 2, std::chrono::milliseconds{2000});
        }
        if (!read && patient) lost = true;
        if (!read && patient) LOG_ERROR(Frontend, "Network folder: {} was lost while reading", remote->address.Name());
        lock.lock();
        for (std::size_t i = 0; i < count; ++i) {
            if (!read) {
                chunks.erase(index + i);
                continue;
            }
            auto& entry = chunks[index + i];
            const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(i * Chunk);
            entry.bytes.assign(begin, begin + static_cast<std::ptrdiff_t>(std::min(Chunk, bytes.size() - i * Chunk)));
            entry.used = ++turn;
            entry.ready = true;
        }
        Trim();
        arrived.notify_all();
        return read;
    }
    void Trim() const {
        while (chunks.size() > MaxChunks) {
            auto oldest = chunks.end();
            for (auto it = chunks.begin(); it != chunks.end(); ++it)
                if (it->second.ready && (oldest == chunks.end() || it->second.used < oldest->second.used)) oldest = it;
            if (oldest == chunks.end()) return;
            chunks.erase(oldest);
        }
    }
    void LookAhead(std::size_t first, std::size_t last) const {
        // One dump holds many files: several readers go ahead in different places at once.
        auto* reader = &readers[0];
        for (auto& candidate : readers) {
            if (candidate.used != 0 && first <= candidate.next && last + 1 >= candidate.next) { reader = &candidate; break; }
            if (candidate.used < reader->used) reader = &candidate;
        }
        const bool ahead_of = reader->used != 0 && first <= reader->next && last + 1 >= reader->next;
        reader->used = ++turn;
        if (!ahead_of) { *reader = {last + 1, 0, reader->used}; return; }
        if (last + 1 == reader->next) return; // Still inside the same chunk.
        reader->next = last + 1;
        reader->run = std::min(reader->run + 1, 4u);
        const std::size_t end = (size + Chunk - 1) / Chunk;
        std::size_t from = last + 1;
        const std::size_t to = std::min(end, from + (std::size_t{1} << reader->run));
        while (from < to && chunks.contains(from)) ++from;
        // Top up in halves, not one chunk at a time.
        if (from >= to || (from != last + 1 && to - from < 4 && to != end)) return;
        std::size_t count = 0;
        while (from + count < to && count < MaxRun && !chunks.contains(from + count)) ++count;
        if (jobs.size() >= 4) return;
        jobs.emplace_back(from, count);
        if (!ahead.joinable()) ahead = std::jthread{[this](std::stop_token stop) { Ahead(stop); }};
        wanted.notify_one();
    }
    void Ahead(std::stop_token stop) const {
        std::unique_lock lock{mutex};
        while (wanted.wait(lock, stop, [this] { return !jobs.empty(); }) && !stop.stop_requested()) {
            auto [index, count] = jobs.front();
            jobs.pop_front();
            while (count != 0 && chunks.contains(index)) { ++index; --count; }
            std::size_t run = 0;
            while (run < count && !chunks.contains(index + run)) ++run;
            if (run != 0) Fetch(lock, index, run, false);
        }
    }

    const std::shared_ptr<Remote> remote;
    const std::string token, relative, name;
    const std::size_t size;
    mutable std::mutex mutex;
    mutable std::condition_variable arrived;
    mutable std::condition_variable_any wanted;
    mutable std::map<std::size_t, Entry> chunks;
    mutable std::array<Reader, 6> readers{};
    mutable std::deque<std::pair<std::size_t, std::size_t>> jobs;
    mutable std::uint64_t turn{};
    mutable std::atomic<bool> lost{};
    mutable std::jthread ahead;
};

class NetworkDirectory final : public FileSys::ReadOnlyVfsDirectory {
public:
    NetworkDirectory(std::string token_, std::string relative_) : token{std::move(token_)}, relative{std::move(relative_)} {}
    std::string GetName() const override {
        const auto slash = relative.rfind('/');
        return slash == std::string::npos ? relative : relative.substr(slash + 1);
    }
    std::string GetFullPath() const override { return MakeStoragePath(token, relative); }
    FileSys::VirtualDir GetParentDirectory() const override {
        if (relative.empty()) return {};
        const auto slash = relative.rfind('/');
        return std::make_shared<NetworkDirectory>(token, slash == std::string::npos ? "" : relative.substr(0, slash));
    }
    FileSys::VirtualFile GetFileRelative(std::string_view path) const override {
        if (path.empty() || !ValidStorageRelative(path)) return {};
        return OpenNetworkFile(token, Child(path));
    }
    FileSys::VirtualDir GetDirectoryRelative(std::string_view path) const override {
        if (!ValidStorageRelative(path)) return {};
        if (path.empty()) return OpenNetworkFolder(token, relative);
        try {
            const auto item = FindNetworkItem(token, Child(path));
            return item && item->folder ? OpenNetworkFolder(token, Child(path)) : FileSys::VirtualDir{};
        } catch (const std::exception&) { return {}; }
    }
    std::vector<FileSys::VirtualFile> GetFiles() const override {
        std::vector<FileSys::VirtualFile> result;
        for (const auto& item : Items())
            if (!item.folder)
                if (auto file = OpenNetworkFile(token, Child(item.name))) result.push_back(std::move(file));
        return result;
    }
    std::vector<FileSys::VirtualDir> GetSubdirectories() const override {
        std::vector<FileSys::VirtualDir> result;
        for (const auto& item : Items())
            if (item.folder) result.push_back(std::make_shared<NetworkDirectory>(token, Child(item.name)));
        return result;
    }

private:
    std::string Child(std::string_view path) const {
        return relative.empty() ? std::string{path} : relative + "/" + std::string{path};
    }
    std::vector<NetworkItem> Items() const {
        try { return ListNetworkFolder(token, relative); }
        catch (const std::exception&) { return {}; }
    }
    std::string token, relative;
};
} // namespace

// --- Addresses -----------------------------------------------------------------------------------

std::string NetworkAddress::Name() const {
    std::string last = !folder.empty() ? folder : share;
    while (!last.empty() && last.back() == '/') last.pop_back();
    if (const auto slash = last.rfind('/'); slash != std::string::npos) last.erase(0, slash + 1);
    return last.empty() ? host : host + "/" + last;
}

std::optional<NetworkAddress> ParseNetworkAddress(std::string_view typed) {
    std::string text{typed};
    while (!text.empty() && text.back() == ' ') text.pop_back();
    while (!text.empty() && text.front() == ' ') text.erase(0, 1);
    for (const unsigned char c : text) if (c < 0x20) return {};
    NetworkAddress result;
    std::string scheme = "smb";
    if (const auto colon = text.find("://"); colon != std::string::npos) {
        scheme = Lower(text.substr(0, colon));
        text.erase(0, colon + 3);
    }
    if (scheme == "smb" || scheme == "smb2" || scheme == "cifs") {
        scheme = "smb";
        std::replace(text.begin(), text.end(), '\\', '/');
        while (text.starts_with('/')) text.erase(0, 1);
    } else if (scheme == "webdav" || scheme == "dav") scheme = "http";
    else if (scheme == "webdavs" || scheme == "davs") scheme = "https";
    else if (scheme != "http" && scheme != "https") return {};
    result.kind = scheme == "smb" ? NetworkAddress::Kind::Smb : NetworkAddress::Kind::Http;

    const auto slash = text.find('/');
    std::string server = text.substr(0, slash);
    std::string path = slash == std::string::npos ? std::string{} : text.substr(slash + 1);
    if (const auto at = server.rfind('@'); at != std::string::npos) {
        const std::string login = server.substr(0, at);
        server.erase(0, at + 1);
        const auto colon = login.find(':');
        result.user = login.substr(0, colon);
        if (colon != std::string::npos) result.password = login.substr(colon + 1);
    }
    if (server.empty() || server.find_first_of(" ?#") != std::string::npos) return {};
    result.host = server;

    if (result.kind == NetworkAddress::Kind::Smb) {
        while (path.ends_with('/')) path.pop_back();
        const auto next = path.find('/');
        result.share = path.substr(0, next);
        result.folder = next == std::string::npos ? std::string{} : path.substr(next + 1);
        if (result.share.empty() || !ValidStorageRelative(result.share) || !ValidStorageRelative(result.folder)) return {};
        result.address = "smb://" + result.host + "/" + path;
        return result;
    }
    try {
        const winrt::Windows::Foundation::Uri uri{winrt::to_hstring(scheme + "://" + server + "/" + path)};
        const std::string canonical_path = winrt::to_string(uri.Path());
        const std::string query = winrt::to_string(uri.Query());
        const std::string name = canonical_path.substr(canonical_path.rfind('/') + 1);
        const auto dot = name.rfind('.');
        const std::string extension = dot == std::string::npos ? std::string{} : Lower(name.substr(dot));
        const bool file = extension == ".nsp" || extension == ".xci" || extension == ".nsz" || extension == ".xcz" ||
                          extension == ".nro";
        result.address = scheme + "://" + server + canonical_path;
        if (file) result.address += query; // A shared link may carry its key there.
        else if (!result.address.ends_with('/')) result.address += '/';
        result.folder = winrt::to_string(winrt::Windows::Foundation::Uri::UnescapeComponent(uri.Path()));
        if (result.folder.starts_with('/')) result.folder.erase(0, 1);
        return result;
    } catch (const winrt::hresult_error&) { return {}; }
}

NetworkStorageError NetworkError(Kind kind, const NetworkAddress& address, std::string_view detail) {
    const auto name = winrt::to_hstring(address.Name());
    if (!detail.empty()) LOG_WARNING(Frontend, "Network folder: {}: {}", address.Name(), detail);
    std::wstring text;
    switch (kind) {
    case Kind::Unreachable: text = I18n::Format(T::NetworkFolderUnreachable, {name}); break;
    case Kind::Refused:     text = I18n::Format(T::NetworkFolderRefused, {name}); break;
    case Kind::Missing:     text = I18n::Format(T::NetworkFolderMissing, {name}); break;
    case Kind::NoRanges:    text = I18n::Format(T::NetworkFolderNoRanges, {name}); break;
    default:                text = I18n::Format(T::NetworkFolderFailed, {name, winrt::to_hstring(detail)}); break;
    }
    return {kind, I18n::ToUtf8(text)};
}

// --- Saved folders, for the library --------------------------------------------------------------

std::vector<NetworkSource> NetworkSources() {
    std::vector<Saved> all;
    {
        std::scoped_lock lock{saved_mutex};
        all = LoadSaved();
    }
    std::vector<NetworkSource> result;
    for (const auto& saved : all) result.push_back({saved.token, ParseNetworkAddress(saved.address)->Name()});
    return result;
}

std::string AddNetworkSource(NetworkAddress address) {
    try {
        EnsureApartment();
        if (address.kind == NetworkAddress::Kind::Http && !address.password.empty() &&
            address.address.starts_with("http://") && !IsLocalHost(address.host))
            return I18n::ToUtf8(I18n::Tr(T::NetworkFolderNeedsHttps));
        auto remote = std::make_shared<Remote>(address);
        remote->Run(true, [](NetworkConnection& connection) { return connection.List({}); });

        std::string token;
        {
            std::scoped_lock lock{saved_mutex};
            auto all = LoadSaved();
            const auto known = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return s.address == address.address; });
            if (known != all.end()) {
                token = known->token; // The same folder again: only its login changes.
                known->user = address.user;
            } else {
                if (all.size() >= MaxSources) return I18n::ToUtf8(I18n::Tr(T::FolderLimit));
                token = NewToken();
                all.push_back({token, address.address, address.user});
            }
            if (!SavePassword(token, address.password) || !StoreSaved(all))
                return I18n::ToUtf8(I18n::Tr(T::SystemSaveFailed));
        }
        std::scoped_lock lock{remotes_mutex};
        remotes.insert_or_assign(token, std::move(remote));
        LOG_INFO(Frontend, "Network folder: added {}", address.Name());
        return {};
    } catch (const NetworkStorageError& e) {
        return e.what();
    } catch (const winrt::hresult_error& e) {
        return NetworkError(Kind::Other, address, winrt::to_string(e.message())).what();
    } catch (const std::exception& e) {
        return NetworkError(Kind::Other, address, e.what()).what();
    }
}

void ForgetNetworkSource(std::string_view token) {
    {
        std::scoped_lock lock{saved_mutex};
        auto all = LoadSaved();
        std::erase_if(all, [&](const Saved& s) { return s.token == token; });
        if (!StoreSaved(all)) throw std::runtime_error("network folders not saved");
    }
    ForgetPassword(token);
    std::shared_ptr<Remote> gone; // Its connections close outside the lock.
    std::scoped_lock lock{remotes_mutex};
    if (const auto found = remotes.find(token); found != remotes.end()) {
        gone = std::move(found->second);
        remotes.erase(found);
    }
}

std::vector<NetworkItem> ListNetworkFolder(std::string_view token, std::string_view relative) {
    const auto remote = RequireRemote(token);
    return remote->Run(false, [&](NetworkConnection& c) { return c.List(std::string{relative}); });
}
std::optional<NetworkItem> FindNetworkItem(std::string_view token, std::string_view relative) {
    const auto remote = RequireRemote(token);
    return remote->Run(false, [&](NetworkConnection& c) { return c.Find(std::string{relative}); });
}

FileSys::VirtualFile OpenNetworkFile(std::string_view token, std::string_view relative) {
    try {
        auto item = FindNetworkItem(token, relative);
        if (!item || item->folder) return {};
        LOG_INFO(Frontend, "Network folder: opened size={} path={}", item->size, relative);
        return std::make_shared<NetworkFile>(RequireRemote(token), std::string{token}, std::string{relative}, std::move(*item));
    } catch (const std::exception& e) {
        LOG_WARNING(Frontend, "Network folder: open failed {}: {}", relative, e.what());
        return {};
    }
}
FileSys::VirtualDir OpenNetworkFolder(std::string_view token, std::string_view relative) {
    return std::make_shared<NetworkDirectory>(std::string{token}, std::string{relative});
}

} // namespace Jadyx
