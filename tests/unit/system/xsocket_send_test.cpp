/**
 * @file        system/xsocket_send_test.cpp
 * @brief       Tests for datagrams a title sends: where they go, what net_lan
 *              off lets out, and how the request, a wait's limit and an XNet
 *              block's release are reported
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/kernel/xam/network_overlapped.h>
#include <rex/net/xnet_blocks.h>
#include <rex/platform.h>
#include <rex/system/xevent.h>
#include <rex/system/xobject.h>
#include <rex/system/xsocket.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#endif

REXCVAR_DECLARE(bool, net_lan);

using rex::X_STATUS;
using rex::kernel::xam::CompleteDatagramSend;
using rex::kernel::xam::WsaTimeoutToTicks;
using rex::kernel::xam::XWSAOVERLAPPED;
using rex::net::XNetBlocks;
using rex::system::N_XSOCKADDR_IN;
using rex::system::object_ref;
using rex::system::XSOCKADDR_IN;
using rex::system::XSocket;

namespace {

constexpr uint32_t kLoopback = 0x7F000001;

struct HostSockets {
#if REX_PLATFORM_WIN32
  HostSockets() {
    WSADATA wsa;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
  }
  ~HostSockets() { WSACleanup(); }
#endif
};

struct NetLan {
  explicit NetLan(bool on) : previous(REXCVAR_GET(net_lan)) { REXCVAR_SET(net_lan, on); }
  ~NetLan() { REXCVAR_SET(net_lan, previous); }
  bool previous;
};

object_ref<XSocket> Datagram() {
  // No kernel state: the objects are not put into an object table.
  auto socket = object_ref<XSocket>(new XSocket(nullptr));
  REQUIRE(socket->Initialize(XSocket::X_AF_INET, XSocket::X_SOCK_DGRAM, XSocket::X_IPPROTO_UDP) ==
          X_STATUS_SUCCESS);
  return socket;
}

// An address as the title gives it.
N_XSOCKADDR_IN Address(uint32_t ip, uint16_t port) {
  N_XSOCKADDR_IN address;
  address.sin_family = 2;
  address.sin_addr = ip;
  address.sin_port = port;
  std::memset(address.x_sin_zero, 0, sizeof(address.x_sin_zero));
  return address;
}

sockaddr_in HostAddress(XSocket& socket) {
  sockaddr_in address{};
  socklen_t size = sizeof(address);
  REQUIRE(getsockname(socket.native_handle(), reinterpret_cast<sockaddr*>(&address), &size) == 0);
  return address;
}

// Bound to a free loopback port by the host itself; the port, as a number.
uint16_t BindAnyPort(XSocket& socket) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(bind(socket.native_handle(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) ==
          0);
  return ntohs(HostAddress(socket).sin_port);
}

// Bound by the title to a privileged port that is free on this machine.
uint16_t BindPrivilegedPort(XSocket& socket, uint16_t first) {
  for (uint16_t port = first; port < first + 20; ++port) {
    N_XSOCKADDR_IN address = Address(kLoopback, port);
    if (socket.Bind(&address, sizeof(address)) == X_STATUS_SUCCESS) {
      return port;
    }
  }
  FAIL("No free port");
  return 0;
}

// So that a datagram that never arrives fails the test instead of hanging it.
bool WaitReadable(XSocket& socket, int milliseconds) {
  fd_set readable;
  FD_ZERO(&readable);
#if REX_PLATFORM_WIN32
  FD_SET(static_cast<SOCKET>(socket.native_handle()), &readable);
#else
  FD_SET(static_cast<int>(socket.native_handle()), &readable);
#endif
  timeval timeout{milliseconds / 1000, (milliseconds % 1000) * 1000};
  return select(static_cast<int>(socket.native_handle()) + 1, &readable, nullptr, nullptr,
                &timeout) == 1;
}

int Send(XSocket& socket, const char* text, N_XSOCKADDR_IN to) {
  std::string data(text);
  return socket.SendTo(reinterpret_cast<uint8_t*>(data.data()), uint32_t(data.size()), 0, &to,
                       sizeof(to));
}

}  // namespace

TEST_CASE("A datagram goes to the address and port the title names", "[net]") {
  HostSockets host;
  NetLan lan(true);
  auto receiver = Datagram();
  auto sender = Datagram();
  const uint16_t receiver_port = BindAnyPort(*receiver);
  const uint16_t sender_port = BindAnyPort(*sender);

  REQUIRE(Send(*sender, "abc", Address(kLoopback, receiver_port)) == 3);
  REQUIRE(WaitReadable(*receiver, 2000));
  uint8_t data[8] = {};
  N_XSOCKADDR_IN from = Address(0, 0);
  uint32_t from_size = sizeof(from);
  REQUIRE(receiver->RecvFrom(data, sizeof(data), 0, &from, &from_size) == 3);
  CHECK(std::memcmp(data, "abc", 3) == 0);
  CHECK(uint32_t(from.sin_addr) == kLoopback);
  CHECK(uint16_t(from.sin_port) == XSocket::GuestPortFromHost(sender_port));

  // The title answers to the sender it was given.
  REQUIRE(Send(*receiver, "de", from) == 2);
  CHECK(WaitReadable(*sender, 2000));
}

TEST_CASE("Titles on privileged ports reach each other by those ports", "[net]") {
  static_assert(XSocket::GuestPortFromHost(XSocket::HostPortForBind(1)) == 1);
  static_assert(XSocket::GuestPortFromHost(XSocket::HostPortForBind(1000)) == 1000);
  static_assert(XSocket::GuestPortFromHost(XSocket::HostPortForBind(1023)) == 1023);
  static_assert(XSocket::GuestPortFromHost(0) == 0);
  static_assert(XSocket::GuestPortFromHost(1024) == 1024);
  static_assert(XSocket::GuestPortFromHost(3074) == 3074);
  static_assert(XSocket::GuestPortFromHost(10000) == 10000);
  static_assert(XSocket::GuestPortFromHost(11024) == 11024);

  HostSockets host;
  NetLan lan(true);
  auto receiver = Datagram();
  auto sender = Datagram();
  const uint16_t receiver_port = BindPrivilegedPort(*receiver, 900);
  const uint16_t sender_port = BindPrivilegedPort(*sender, 940);
  REQUIRE(ntohs(HostAddress(*receiver).sin_port) == receiver_port + 10000);

  // Both kinds of receive name the sender by the port it bound.
  REQUIRE(Send(*sender, "one", Address(kLoopback, receiver_port)) == 3);
  REQUIRE(WaitReadable(*receiver, 2000));
  uint8_t data[8] = {};
  N_XSOCKADDR_IN from = Address(0, 0);
  REQUIRE(receiver->RecvFrom(data, sizeof(data), 0, &from, nullptr) == 3);
  CHECK(uint16_t(from.sin_port) == sender_port);

  REQUIRE(Send(*sender, "two", Address(kLoopback, receiver_port)) == 3);
  REQUIRE(WaitReadable(*receiver, 2000));
  std::vector<uint8_t> datagram;
  XSOCKADDR_IN source{};
  REQUIRE(receiver->ReceiveDatagram(0, datagram, source) == 0);
  CHECK(datagram == std::vector<uint8_t>{'t', 'w', 'o'});
  CHECK(uint32_t(source.sin_addr) == kLoopback);
  CHECK(uint16_t(source.sin_port) == sender_port);
}

TEST_CASE("With net_lan off nothing is sent past this machine", "[net]") {
  HostSockets host;
  NetLan lan(false);
  auto receiver = Datagram();
  const uint16_t receiver_port = BindAnyPort(*receiver);

  // A documentation address (RFC 5737) and a broadcast: taken, not sent. The
  // socket is not allowed to broadcast, so the host would have refused it.
  auto sender = Datagram();
  CHECK(Send(*sender, "abc", Address(0xC0000201, 3074)) == 3);
  CHECK(Send(*sender, "abcd", Address(0xFFFFFFFF, receiver_port)) == 4);
  CHECK_FALSE(WaitReadable(*receiver, 50));

  // The socket has a local port, as after any send, on the loopback address only.
  const sockaddr_in bound = HostAddress(*sender);
  CHECK(bound.sin_port != 0);
  CHECK(ntohl(bound.sin_addr.s_addr) == kLoopback);

  // Sockets on this machine still talk.
  REQUIRE(Send(*sender, "ab", Address(kLoopback, receiver_port)) == 2);
  CHECK(WaitReadable(*receiver, 2000));
}

TEST_CASE("A refused send is reported with its Winsock error", "[net]") {
  HostSockets host;
  NetLan lan(true);
  auto receiver = Datagram();
  auto sender = Datagram();
  N_XSOCKADDR_IN to = Address(kLoopback, BindAnyPort(*receiver));
  // Larger than any UDP datagram.
  std::vector<uint8_t> data(70000);
  REQUIRE(sender->SendTo(data.data(), uint32_t(data.size()), 0, &to, sizeof(to)) == -1);
  CHECK(XSocket::LastHostError() == 10040);  // WSAEMSGSIZE
}

TEST_CASE("An overlapped send is complete when it returns", "[net]") {
  XWSAOVERLAPPED overlapped{};
  overlapped.internal = 0x103;  // STATUS_PENDING
  overlapped.internal_high = 77;
  overlapped.offset.low = 0x8000;
  overlapped.event_handle = 0xF8000010;
  rex::system::XEvent event(nullptr);
  rex::system::X_DISPATCH_HEADER header{};
  event.InitializeNative(&header, &header);
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();

  CompleteDatagramSend(12, overlapped, &event);
  CHECK(uint32_t(overlapped.internal) == 0);
  CHECK(uint32_t(overlapped.internal_high) == 12);
  CHECK(uint32_t(overlapped.offset.low) == 0);
  CHECK(uint32_t(overlapped.event_handle) == 0xF8000010);
  uint32_t state = 0;
  event.Query(nullptr, &state);
  CHECK(state == 1);

  // Without an event.
  overlapped.internal = 0x103;
  CompleteDatagramSend(3, overlapped, nullptr);
  CHECK(uint32_t(overlapped.internal) == 0);
  CHECK(uint32_t(overlapped.internal_high) == 3);
}

TEST_CASE("A Winsock wait's limit reaches the kernel as a time from now", "[net]") {
  struct Kernel : rex::system::XObject {
    using XObject::TimeoutTicksToMs;
  };
  static_assert(WsaTimeoutToTicks(0) == 0);
  static_assert(int64_t(WsaTimeoutToTicks(1)) == -10000);
  // The kernel's own conversion gives the milliseconds back. A positive number
  // is a date, and such a wait ended at once.
  for (uint32_t milliseconds : {0u, 1u, 16u, 200u, 60000u, 0xFFFFFFFEu}) {
    CAPTURE(milliseconds);
    CHECK(Kernel::TimeoutTicksToMs(int64_t(WsaTimeoutToTicks(milliseconds))) == milliseconds);
  }
}

TEST_CASE("XNet releases only the blocks it gave out", "[net]") {
  XNetBlocks blocks;
  blocks.Add(XNetBlocks::Kind::kQos, 0x40001000);
  blocks.Add(XNetBlocks::Kind::kDns, 0x40002000);
  // The title's own memory, another kind of block, no block.
  CHECK_FALSE(blocks.Remove(XNetBlocks::Kind::kQos, 0x40003000));
  CHECK_FALSE(blocks.Remove(XNetBlocks::Kind::kDns, 0x40001000));
  CHECK_FALSE(blocks.Remove(XNetBlocks::Kind::kQos, 0));
  // Each block once.
  CHECK(blocks.Remove(XNetBlocks::Kind::kQos, 0x40001000));
  CHECK_FALSE(blocks.Remove(XNetBlocks::Kind::kQos, 0x40001000));
  CHECK(blocks.Remove(XNetBlocks::Kind::kDns, 0x40002000));
  // An allocation that failed is no block; an address may be given out again.
  blocks.Add(XNetBlocks::Kind::kDns, 0);
  CHECK_FALSE(blocks.Remove(XNetBlocks::Kind::kDns, 0));
  blocks.Add(XNetBlocks::Kind::kDns, 0x40001000);
  CHECK(blocks.Remove(XNetBlocks::Kind::kDns, 0x40001000));
}
