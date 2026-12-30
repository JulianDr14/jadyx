// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/network_backend.h"

// NAS and PC shared folders, through libsmb2 (LGPL-2.1-or-later, Ronnie Sahlberg and contributors).

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <list>

extern "C" {
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
}

namespace Jadyx {
namespace {
using Kind = NetworkStorageError::Kind;
constexpr int TimeoutSeconds = 6;
constexpr std::size_t MaxOpenFiles = 8;
constexpr std::uint32_t MaxRead = 1024 * 1024;

class SmbConnection final : public NetworkConnection {
public:
    explicit SmbConnection(const NetworkAddress& address_) : address{address_} {
        static const bool sockets = [] { WSADATA data{}; return WSAStartup(MAKEWORD(2, 2), &data) == 0; }();
        context = sockets ? smb2_init_context() : nullptr;
        if (!context) throw NetworkError(Kind::Other, address, "SMB is not available");
        smb2_set_timeout(context, TimeoutSeconds);
        smb2_set_security_mode(context, SMB2_NEGOTIATE_SIGNING_ENABLED);
        std::string user = address.user.empty() ? "Guest" : address.user;
        if (const auto slash = user.find('\\'); slash != std::string::npos) {
            smb2_set_domain(context, user.substr(0, slash).c_str());
            user.erase(0, slash + 1);
        }
        smb2_set_user(context, user.c_str());
        smb2_set_password(context, address.password.c_str());
        if (smb2_connect_share(context, address.host.c_str(), address.share.c_str(), user.c_str()) < 0) {
            const auto error = Error(true);
            smb2_destroy_context(context);
            throw error;
        }
    }
    ~SmbConnection() override {
        // Closes the socket and frees the open files; the server drops its handles with it. A polite
        // sign-off would wait for a server that may be gone.
        smb2_destroy_context(context);
    }

    std::vector<NetworkItem> List(const std::string& relative) override {
        auto* const folder = smb2_opendir(context, Full(relative).c_str());
        if (!folder) throw Error();
        std::vector<NetworkItem> result;
        while (const auto* const entry = smb2_readdir(context, folder)) {
            const std::string_view name{entry->name};
            if (name == "." || name == "..") continue;
            result.push_back(Item(std::string{name}, entry->st));
        }
        smb2_closedir(context, folder);
        return result;
    }

    std::optional<NetworkItem> Find(const std::string& relative) override {
        smb2_stat_64 stat{};
        if (const int status = smb2_stat(context, Full(relative).c_str(), &stat); status < 0) {
            // Unlike the other calls, this one leaves no NT status behind, only its return value.
            // Taking a missing file for a lost server would rest the whole folder.
            if (status == -ENOENT || status == -ENOTDIR) return std::nullopt;
            throw NetworkError(status == -EACCES ? Kind::Refused : Kind::Unreachable, address, Detail());
        }
        const auto slash = relative.rfind('/');
        return Item(slash == std::string::npos ? relative : relative.substr(slash + 1), stat);
    }

    void Read(const std::string& relative, std::uint64_t offset, std::uint8_t* data, std::size_t size) override {
        auto* const handle = Open(relative);
        const auto most = std::max<std::uint32_t>(64 * 1024, std::min(MaxRead, smb2_get_max_read_size(context)));
        while (size != 0) {
            const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(size, most));
            const int done = smb2_pread(context, handle, data, count, offset);
            if (done <= 0) throw done == 0 ? NetworkError(Kind::Other, address, "the file is shorter now") : Error();
            data += done;
            offset += static_cast<std::uint64_t>(done);
            size -= static_cast<std::size_t>(done);
        }
    }

private:
    struct OpenFile {
        std::string path;
        smb2fh* handle{};
    };

    [[nodiscard]] std::string Full(const std::string& relative) const {
        if (address.folder.empty()) return relative;
        return relative.empty() ? address.folder : address.folder + "/" + relative;
    }
    static NetworkItem Item(std::string name, const smb2_stat_64& stat) {
        const bool folder = stat.smb2_type == SMB2_TYPE_DIRECTORY;
        return {std::move(name), folder, folder ? 0 : stat.smb2_size, static_cast<std::int64_t>(stat.smb2_mtime),
                stat.smb2_mtime * 1'000'000'000ull + stat.smb2_mtime_nsec + 1};
    }
    smb2fh* Open(const std::string& relative) {
        for (auto it = files.begin(); it != files.end(); ++it) {
            if (it->path != relative) continue;
            files.splice(files.begin(), files, it);
            return files.front().handle;
        }
        auto* const handle = smb2_open(context, Full(relative).c_str(), O_RDONLY);
        if (!handle) throw Error();
        if (files.size() >= MaxOpenFiles) {
            smb2_close(context, files.back().handle);
            files.pop_back();
        }
        files.push_front({relative, handle});
        return handle;
    }
    [[nodiscard]] std::string Detail() const {
        const char* const text = smb2_get_error(context);
        return text ? text : "";
    }
    [[nodiscard]] NetworkStorageError Error(bool connecting = false) const {
        const std::string detail = Detail();
        const auto status = static_cast<std::uint32_t>(smb2_get_nterror(context));
        // The status outlives its call: without this, a connection lost after a missing file would
        // still report the missing file, and be kept.
        smb2_set_error(context, "");
        switch (status) {
        case 0xC000006D: // STATUS_LOGON_FAILURE
        case 0xC000006E: // STATUS_ACCOUNT_RESTRICTION
        case 0xC0000022: // STATUS_ACCESS_DENIED
        case 0xC0000064: // STATUS_NO_SUCH_USER
        case 0xC000006A: // STATUS_WRONG_PASSWORD
        case 0xC0000072: // STATUS_ACCOUNT_DISABLED
        case 0xC0000234: // STATUS_ACCOUNT_LOCKED_OUT
            return NetworkError(Kind::Refused, address, detail);
        case 0xC00000CC: // STATUS_BAD_NETWORK_NAME
        case 0xC0000034: // STATUS_OBJECT_NAME_NOT_FOUND
        case 0xC000003A: // STATUS_OBJECT_PATH_NOT_FOUND
        case 0xC000000F: // STATUS_NO_SUCH_FILE
        case 0xC0000103: // STATUS_NOT_A_DIRECTORY
            return NetworkError(Kind::Missing, address, detail);
        case 0:
            return NetworkError(Kind::Unreachable, address, detail);
        default:
            return NetworkError(connecting ? Kind::Other : Kind::Unreachable, address, detail);
        }
    }

    NetworkAddress address;
    smb2_context* context{};
    std::list<OpenFile> files; ///< Most recently used first.
};
} // namespace

std::unique_ptr<NetworkConnection> ConnectSmb(const NetworkAddress& address) {
    return std::make_unique<SmbConnection>(address);
}
} // namespace Jadyx
