// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Plugin loaders serve their log, and their plugins', on a TCP port for a computer to connect to.
// While the frontend listens (core/guest_messages.h), a guest socket bound to that port becomes one
// of these: its first accept returns a client at once, and what the guest sends to it goes to the
// listener. No host socket is involved, so it works offline and nothing on the network can connect.

#include <atomic>
#include <memory>

#include "core/guest_messages.h"
#include "core/internal_network/sockets.h"

namespace Service::Sockets {

constexpr u16 GuestLogPort = 6969;

class GuestLogSocket final : public Network::SocketBase {
public:
    enum class Role : u8 { Listener, Client };

    explicit GuestLogSocket(Role role_) : role{role_} {}

    std::pair<AcceptResult, Network::Errno> Accept() override {
        if (role != Role::Listener) return {AcceptResult{}, Network::Errno::INVAL};
        if (accepted.exchange(true)) return {AcceptResult{}, Network::Errno::AGAIN};
        return {AcceptResult{std::make_unique<GuestLogSocket>(Role::Client), Peer()}, Network::Errno::SUCCESS};
    }
    std::pair<s32, Network::Errno> Send(std::span<const u8> message, int) override {
        if (role != Role::Client) return {-1, Network::Errno::NOTCONN};
        Core::SendGuestMessage("log", {reinterpret_cast<const char*>(message.data()), message.size()});
        return {static_cast<s32>(message.size()), Network::Errno::SUCCESS};
    }
    std::pair<s32, Network::Errno> SendTo(u32, std::span<const u8> message, const Network::SockAddrIn*) override {
        return Send(message, 0);
    }
    // The client never says anything.
    std::pair<s32, Network::Errno> Recv(int, std::span<u8>) override {
        return {-1, Network::Errno::AGAIN};
    }
    std::pair<s32, Network::Errno> RecvFrom(int, std::span<u8>, Network::SockAddrIn*) override {
        return {-1, Network::Errno::AGAIN};
    }
    std::pair<Network::SockAddrIn, Network::Errno> GetPeerName() override {
        return {Peer(), role == Role::Client ? Network::Errno::SUCCESS : Network::Errno::NOTCONN};
    }
    std::pair<Network::SockAddrIn, Network::Errno> GetSockName() override {
        return {Peer(), Network::Errno::SUCCESS};
    }
    std::pair<Network::Errno, Network::Errno> GetPendingError() override {
        return {Network::Errno::SUCCESS, Network::Errno::SUCCESS};
    }
    Network::Errno Initialize(Network::Domain, Network::Type, Network::Protocol) override { return Ok(); }
    Network::Errno Close() override { return Ok(); }
    Network::Errno Connect(Network::SockAddrIn) override { return Network::Errno::ISCONN; }
    Network::Errno Bind(Network::SockAddrIn) override { return Ok(); }
    Network::Errno Listen(s32) override { return Ok(); }
    Network::Errno Shutdown(Network::ShutdownHow) override { return Ok(); }
    Network::Errno SetLinger(bool, u32) override { return Ok(); }
    Network::Errno SetReuseAddr(bool) override { return Ok(); }
    Network::Errno SetKeepAlive(bool) override { return Ok(); }
    Network::Errno SetBroadcast(bool) override { return Ok(); }
    Network::Errno SetSndBuf(u32) override { return Ok(); }
    Network::Errno SetRcvBuf(u32) override { return Ok(); }
    Network::Errno SetSndTimeo(u32) override { return Ok(); }
    Network::Errno SetRcvTimeo(u32) override { return Ok(); }
    Network::Errno SetNonBlock(bool) override { return Ok(); }
    bool IsOpened() const override { return true; }
    void HandleProxyPacket(const Network::ProxyPacket&) override {}

private:
    static constexpr Network::Errno Ok() { return Network::Errno::SUCCESS; }
    static Network::SockAddrIn Peer() {
        Network::SockAddrIn address{};
        address.family = Network::Domain::INET;
        address.ip = {127, 0, 0, 1};
        address.portno = GuestLogPort;
        return address;
    }

    Role role;
    std::atomic<bool> accepted{false};
};

} // namespace Service::Sockets
