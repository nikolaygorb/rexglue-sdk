/**
 * @file        system/xsocket_accept_test.cpp
 * @brief       Tests for XSocket::Accept address handling
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <array>
#include <cstring>
#include <chrono>
#include <future>
#include <vector>

#include <rex/net/socket.h>
#include <rex/kernel/xam/network_overlapped.h>
#include <rex/platform.h>
#include <rex/system/xevent.h>
#include <rex/system/xsocket.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

using rex::X_STATUS;
using rex::X_HRESULT;
using rex::system::N_XSOCKADDR;
using rex::system::object_ref;
using rex::system::XSocket;

TEST_CASE("Guest-only socket flags round trip independently", "[net]") {
  auto socket = object_ref<XSocket>(new XSocket(nullptr));
  rex::be<uint32_t> value = 0;
  uint32_t length = 4;
  REQUIRE(socket->GetOption(0xFFFF, 0x5801, &value, &length) == X_STATUS_SUCCESS);
  CHECK(uint32_t(value) == 0);
  value = 1;
  REQUIRE(socket->SetOption(0xFFFF, 0x5801, &value, 4) == X_STATUS_SUCCESS);
  REQUIRE(socket->GetOption(0xFFFF, 0x5802, &value, &length) == X_STATUS_SUCCESS);
  CHECK(uint32_t(value) == 0);
  REQUIRE(socket->GetOption(0xFFFF, 0x5801, &value, &length) == X_STATUS_SUCCESS);
  CHECK(uint32_t(value) == 1);
  value = 0;
  CHECK(socket->SetOption(0xFFFF, 0x5801, &value, 4) == X_STATUS_SUCCESS);
  length = 3;
  CHECK(socket->GetOption(0xFFFF, 0x5801, &value, &length) == X_STATUS_INVALID_PARAMETER);
  CHECK(socket->SetOption(0xFFFF, 0x5802, &value, 3) == X_STATUS_INVALID_PARAMETER);
}

TEST_CASE("Guest overlapped datagram completion scatters and publishes errors", "[net]") {
  using rex::kernel::xam::CompleteDatagramReceive;
  using rex::kernel::xam::XWSAOVERLAPPED;
  using rex::system::XSOCKADDR_IN;
  XWSAOVERLAPPED overlapped{};
  XSOCKADDR_IN source{}, from{};
  source.sin_family = 2;
  source.sin_addr = 0x7F000001;
  source.sin_port = 1234;
  rex::be<uint32_t> from_size = sizeof(from);
  std::array<uint8_t, 2> first{};
  std::array<uint8_t, 3> second{};
  const std::array<std::span<uint8_t>, 2> buffers{first, second};
  const std::array<uint8_t, 6> payload{1, 2, 3, 4, 5, 6};
  rex::system::XEvent event(nullptr);
  rex::system::X_DISPATCH_HEADER header{};
  event.InitializeNative(&header, &header);
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();

  CompleteDatagramReceive(0, std::span(payload).first(4), buffers, source, &from,
                          &from_size, overlapped, &event);
  CHECK(uint32_t(overlapped.internal) == 0);
  CHECK(uint32_t(overlapped.internal_high) == 4);
  CHECK(uint32_t(overlapped.offset.low) == 0);
  CHECK(first == std::array<uint8_t, 2>{1, 2});
  CHECK(second == std::array<uint8_t, 3>{3, 4, 0});
  CHECK(uint32_t(from.sin_addr) == 0x7F000001);
  CHECK(uint16_t(from.sin_port) == 1234);
  CHECK(uint32_t(from_size) == sizeof(from));
  uint32_t state = 0;
  event.Query(nullptr, &state);
  CHECK(state == 1);

  CompleteDatagramReceive(0, payload, buffers, source, &from, &from_size, overlapped, nullptr);
  CHECK(second == std::array<uint8_t, 3>{3, 4, 5});
  CHECK(uint32_t(overlapped.internal) == X_HRESULT_FROM_WIN32(10040));
  CHECK(uint32_t(overlapped.internal_high) == 5);
  CHECK(uint32_t(overlapped.offset.low) == 0x8000);

  event.Reset();
  from.sin_port = 9876;
  CompleteDatagramReceive(10103, {}, buffers, source, &from, &from_size, overlapped, &event);
  CHECK(uint32_t(overlapped.internal) == X_HRESULT_FROM_WIN32(10103));
  CHECK(uint32_t(overlapped.internal_high) == 0);
  CHECK(uint32_t(overlapped.offset.low) == 0);
  CHECK(uint16_t(from.sin_port) == 9876);
  CHECK(second == std::array<uint8_t, 3>{3, 4, 5});
  event.Query(nullptr, &state);
  CHECK(state == 1);
}

namespace {

// A loopback TCP client connected to the listener's port.
rex::net::SocketHandle ConnectClient(uint16_t port_be) {
  const auto handle = static_cast<rex::net::SocketHandle>(socket(AF_INET, SOCK_STREAM, 0));
  REQUIRE(handle != rex::net::kInvalidSocket);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = port_be;
  REQUIRE(connect(handle, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
  return handle;
}

}  // namespace

TEST_CASE("XSocket::Accept takes an optional address and keeps to its length", "[net]") {
#if REX_PLATFORM_WIN32
  WSADATA wsa;
  REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
  {
    // No kernel state: the objects are not put into an object table.
    auto listener = object_ref<XSocket>(new XSocket(nullptr));
    REQUIRE(listener->Initialize(XSocket::X_AF_INET, XSocket::X_SOCK_STREAM,
                                 XSocket::X_IPPROTO_TCP) == X_STATUS_SUCCESS);
    const auto listen_handle = static_cast<rex::net::SocketHandle>(listener->native_handle());
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(listen_handle, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    REQUIRE(getsockname(listen_handle, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);
    REQUIRE(listener->Listen(4) == X_STATUS_SUCCESS);

    const auto client_a = ConnectClient(addr.sin_port);
    const auto client_b = ConnectClient(addr.sin_port);
    const auto client_c = ConnectClient(addr.sin_port);

    // accept(s, NULL, NULL) is valid.
    int name_len = 0;
    auto accepted_a = listener->Accept(nullptr, &name_len);
    CHECK(accepted_a);

    // A full 16-byte address.
    N_XSOCKADDR name{};
    name_len = static_cast<int>(sizeof(name));
    auto accepted_b = listener->Accept(&name, &name_len);
    CHECK(accepted_b);
    CHECK(name_len == static_cast<int>(sizeof(name)));
    CHECK(name.address_family == AF_INET);

    // A shorter buffer is not written past its length.
    uint8_t buffer[32];
    std::memset(buffer, 0xCD, sizeof(buffer));
    name_len = 8;
    auto accepted_c = listener->Accept(reinterpret_cast<N_XSOCKADDR*>(buffer), &name_len);
    CHECK(accepted_c);
    CHECK(name_len == 8);
    bool tail_untouched = true;
    for (size_t i = 8; i < sizeof(buffer); ++i) {
      tail_untouched &= buffer[i] == 0xCD;
    }
    CHECK(tail_untouched);

    rex::net::socket_close(client_a);
    rex::net::socket_close(client_b);
    rex::net::socket_close(client_c);
  }
#if REX_PLATFORM_WIN32
  WSACleanup();
#endif
}

TEST_CASE("Queued UDP receives complete in order and cancel on close", "[net]") {
  using namespace std::chrono_literals;
#if REX_PLATFORM_WIN32
  WSADATA wsa;
  REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
  {
    struct Result { uint32_t error; std::vector<uint8_t> data; uint32_t ip; };
    // Keep completion storage alive even when a failed REQUIRE unwinds and
    // closes the receiver with pending datagrams.
    std::promise<Result> first, second, cancelled, closed;
    auto first_result = first.get_future(), second_result = second.get_future();
    auto cancelled_result = cancelled.get_future(), closed_result = closed.get_future();
    auto receiver = object_ref<XSocket>(new XSocket(nullptr));
    auto sender = object_ref<XSocket>(new XSocket(nullptr));
    REQUIRE(receiver->Initialize(XSocket::X_AF_INET, XSocket::X_SOCK_DGRAM,
                                 XSocket::X_IPPROTO_UDP) == X_STATUS_SUCCESS);
    REQUIRE(sender->Initialize(XSocket::X_AF_INET, XSocket::X_SOCK_DGRAM,
                               XSocket::X_IPPROTO_UDP) == X_STATUS_SUCCESS);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(receiver->native_handle(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t address_size = sizeof(address);
    REQUIRE(getsockname(receiver->native_handle(), reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
    auto enqueue = [&](std::promise<Result>& promise) {
      return receiver->QueueDatagramReceive(0, &promise,
          [&promise](uint32_t error, std::span<const uint8_t> data, const rex::system::XSOCKADDR_IN& source) {
            promise.set_value({error, {data.begin(), data.end()}, source.sin_addr});
          });
    };
    REQUIRE(enqueue(first) == 0);
    REQUIRE(enqueue(second) == 0);
    CHECK(receiver->IsDatagramReceivePending(&first));
    CHECK(enqueue(first) != 0);
    REQUIRE(sendto(sender->native_handle(), "abc", 3, 0, reinterpret_cast<sockaddr*>(&address), address_size) == 3);
    REQUIRE(sendto(sender->native_handle(), "de", 2, 0, reinterpret_cast<sockaddr*>(&address), address_size) == 2);
    REQUIRE(first_result.wait_for(2s) == std::future_status::ready);
    REQUIRE(second_result.wait_for(2s) == std::future_status::ready);
    auto received = first_result.get();
    CHECK(received.error == 0);
    CHECK(received.data == std::vector<uint8_t>{'a', 'b', 'c'});
    CHECK(received.ip == INADDR_LOOPBACK);
    CHECK(second_result.get().data == std::vector<uint8_t>{'d', 'e'});
    REQUIRE(enqueue(cancelled) == 0);
    receiver->CancelDatagramReceives();
    REQUIRE(cancelled_result.wait_for(2s) == std::future_status::ready);
    CHECK(cancelled_result.get().error == 10103);
    REQUIRE(enqueue(closed) == 0);
    CHECK(receiver->Close() == X_STATUS_SUCCESS);
    REQUIRE(closed_result.wait_for(2s) == std::future_status::ready);
    CHECK(closed_result.get().error == 10103);
    CHECK(enqueue(closed) == 10038);
  }
#if REX_PLATFORM_WIN32
  WSACleanup();
#endif
}
