// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// One connection to a network folder. Used by one thread at a time (network_source.cpp pools them).

#include <memory>
#include <string>

#include "jadyx/storage/network_source.h"

namespace Jadyx {

class NetworkConnection {
public:
    virtual ~NetworkConnection() = default;
    virtual std::vector<NetworkItem> List(const std::string& relative) = 0;
    virtual std::optional<NetworkItem> Find(const std::string& relative) = 0;
    /// Fills the whole buffer; the caller never asks past the end of the file.
    virtual void Read(const std::string& relative, std::uint64_t offset, std::uint8_t* data,
                      std::size_t size) = 0;
};

/// Both throw NetworkStorageError when the folder cannot be reached.
std::unique_ptr<NetworkConnection> ConnectSmb(const NetworkAddress& address);
std::unique_ptr<NetworkConnection> ConnectHttp(const NetworkAddress& address);

/// Builds the player's text for `kind`; `detail` is only logged, and shown for Kind::Other.
NetworkStorageError NetworkError(NetworkStorageError::Kind kind, const NetworkAddress& address,
                                 std::string_view detail = {});

} // namespace Jadyx
