/**
 * @file        system/xsocket_options_test.cpp
 * @brief       Tests for socket options, addresses and errors as Winsock titles
 *              know them
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#include <rex/cvar.h>
#include <rex/platform.h>
#include <rex/system/xobject.h>
#include <rex/system/xsocket.h>
#include <rex/types.h>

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
using rex::system::N_XSOCKADDR;
using rex::system::N_XSOCKADDR_IN;
using rex::system::object_ref;
using rex::system::XSocket;

namespace {

constexpr uint32_t kLoopback = 0x7F000001;
constexpr uint32_t kSocketLevel = 0xFFFF;
constexpr uint32_t kIpLevel = 0;
constexpr uint32_t kNonBlocking = 0x8004667E;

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

object_ref<XSocket> Create(XSocket::Type type) {
  // No kernel state: the objects are not put into an object table.
  auto socket = object_ref<XSocket>(new XSocket(nullptr));
  REQUIRE(socket->Initialize(XSocket::X_AF_INET, type,
                             type == XSocket::X_SOCK_DGRAM ? XSocket::X_IPPROTO_UDP
                                                           : XSocket::X_IPPROTO_TCP) ==
          X_STATUS_SUCCESS);
  return socket;
}

// An address as the title gives it to bind and sendto, and to connect.
N_XSOCKADDR_IN Address(uint32_t ip, uint16_t port) {
  N_XSOCKADDR_IN address;
  address.sin_family = 2;
  address.sin_addr = ip;
  address.sin_port = port;
  std::memset(address.x_sin_zero, 0, sizeof(address.x_sin_zero));
  return address;
}

N_XSOCKADDR Name(uint32_t ip, uint16_t port) {
  N_XSOCKADDR name;
  const N_XSOCKADDR_IN address = Address(ip, port);
  static_assert(sizeof(name) == sizeof(address));
  std::memcpy(&name, &address, sizeof(name));
  return name;
}

uint16_t Port(const N_XSOCKADDR& name) {
  return uint16_t(uint8_t(name.sa_data[0]) << 8 | uint8_t(name.sa_data[1]));
}

uint32_t Ip(const N_XSOCKADDR& name) {
  uint32_t ip = 0;
  for (int i = 2; i < 6; ++i) {
    ip = ip << 8 | uint8_t(name.sa_data[i]);
  }
  return ip;
}

uint16_t OwnPort(XSocket& socket) {
  N_XSOCKADDR name;
  int size = sizeof(name);
  REQUIRE(socket.GetSockName(&name, &size) == X_STATUS_SUCCESS);
  CHECK(size == sizeof(name));
  return Port(name);
}

// Bound to a free loopback port.
uint16_t BindAnyPort(XSocket& socket) {
  N_XSOCKADDR_IN address = Address(kLoopback, 0);
  REQUIRE(socket.Bind(&address, sizeof(address)) == X_STATUS_SUCCESS);
  return OwnPort(socket);
}

X_STATUS Connect(XSocket& socket, uint32_t ip, uint16_t port) {
  N_XSOCKADDR name = Name(ip, port);
  return socket.Connect(&name, sizeof(name));
}

void SetNonBlocking(XSocket& socket) {
  rex::be<uint32_t> on = 1;
  REQUIRE(socket.IOControl(kNonBlocking, reinterpret_cast<uint8_t*>(&on)) == X_STATUS_SUCCESS);
}

// So that something that never comes fails the test instead of hanging it.
bool WaitFor(XSocket& socket, bool writable, int milliseconds = 2000) {
  fd_set set;
  FD_ZERO(&set);
#if REX_PLATFORM_WIN32
  FD_SET(static_cast<SOCKET>(socket.native_handle()), &set);
#else
  FD_SET(static_cast<int>(socket.native_handle()), &set);
#endif
  timeval timeout{milliseconds / 1000, (milliseconds % 1000) * 1000};
  return select(static_cast<int>(socket.native_handle()) + 1, writable ? nullptr : &set,
                writable ? &set : nullptr, nullptr, &timeout) == 1;
}

int SendTo(XSocket& socket, uint16_t port) {
  uint8_t data[3] = {1, 2, 3};
  N_XSOCKADDR_IN to = Address(kLoopback, port);
  return socket.SendTo(data, sizeof(data), 0, &to, sizeof(to));
}

X_STATUS Set(XSocket& socket, uint32_t level, uint32_t name, uint32_t value) {
  rex::be<uint32_t> guest = value;
  return socket.SetOption(level, name, &guest, sizeof(guest));
}

uint32_t Get(XSocket& socket, uint32_t level, uint32_t name) {
  rex::be<uint32_t> guest = 0xCDCDCDCD;
  uint32_t size = sizeof(guest);
  REQUIRE(socket.GetOption(level, name, &guest, &size) == X_STATUS_SUCCESS);
  CHECK(size == sizeof(guest));
  return guest;
}

template <typename T>
T HostGet(XSocket& socket, int level, int name) {
  T value{};
  socklen_t size = sizeof(value);
  REQUIRE(getsockopt(socket.native_handle(), level, name, reinterpret_cast<char*>(&value),
                     &size) == 0);
  return value;
}

}  // namespace

TEST_CASE("A connection being made and a receive with no data are WSAEWOULDBLOCK", "[net]") {
  HostSockets host;
  NetLan lan(true);
  auto listener = Create(XSocket::X_SOCK_STREAM);
  const uint16_t port = BindAnyPort(*listener);
  REQUIRE(listener->Listen(4) == X_STATUS_SUCCESS);
  SetNonBlocking(*listener);
  N_XSOCKADDR name;
  int size = sizeof(name);
  CHECK_FALSE(listener->Accept(&name, &size));
  CHECK(XSocket::LastHostError() == 10035);

  auto client = Create(XSocket::X_SOCK_STREAM);
  SetNonBlocking(*client);
  REQUIRE(XFAILED(Connect(*client, kLoopback, port)));
  CHECK(XSocket::LastHostError() == 10035);
  REQUIRE(WaitFor(*client, true));
  // How a title learns the outcome.
  CHECK(Get(*client, kSocketLevel, 0x1007) == 0);

  REQUIRE(WaitFor(*listener, false));
  size = sizeof(name);
  auto accepted = listener->Accept(&name, &size);
  REQUIRE(accepted);
  CHECK(Port(name) == OwnPort(*client));
  // The connection does not block either, like its listener.
  uint8_t data[4];
  CHECK(accepted->Recv(data, sizeof(data), 0) == -1);
  CHECK(XSocket::LastHostError() == 10035);
}

TEST_CASE("Calls fail with the error Winsock has for them", "[net]") {
  HostSockets host;
  NetLan lan(true);
  auto first = Create(XSocket::X_SOCK_STREAM);
  const uint16_t port = BindAnyPort(*first);
  REQUIRE(first->Listen(1) == X_STATUS_SUCCESS);
  auto second = Create(XSocket::X_SOCK_STREAM);
  N_XSOCKADDR_IN taken = Address(kLoopback, port);
  REQUIRE(XFAILED(second->Bind(&taken, sizeof(taken))));
  CHECK(XSocket::LastHostError() == 10048);  // WSAEADDRINUSE

  N_XSOCKADDR name;
  int size = sizeof(name);
  REQUIRE(XFAILED(second->GetPeerName(&name, &size)));
  CHECK(XSocket::LastHostError() == 10057);  // WSAENOTCONN
  REQUIRE(XFAILED(second->Connect(&name, 4)));
  CHECK(XSocket::LastHostError() == 10014);  // WSAEFAULT
  REQUIRE(XFAILED(second->IOControl(kNonBlocking, nullptr)));
  CHECK(XSocket::LastHostError() == 10014);
  REQUIRE(XFAILED(second->SetOption(kSocketLevel, 0x0004, nullptr, 4)));
  CHECK(XSocket::LastHostError() == 10014);
}

TEST_CASE("A receive's time limit is in milliseconds and ends in WSAETIMEDOUT", "[net]") {
  HostSockets host;
  auto socket = Create(XSocket::X_SOCK_DGRAM);
  BindAnyPort(*socket);
  REQUIRE(Set(*socket, kSocketLevel, 0x1006, 40) == X_STATUS_SUCCESS);
  CHECK(Get(*socket, kSocketLevel, 0x1006) == 40);
  uint8_t data[4];
  REQUIRE(socket->RecvFrom(data, sizeof(data), 0, nullptr, nullptr) == -1);
  CHECK(XSocket::LastHostError() == 10060);
}

TEST_CASE("A peer that left does not break a datagram socket", "[net]") {
  HostSockets host;
  NetLan lan(true);
  auto receiver = Create(XSocket::X_SOCK_DGRAM);
  const uint16_t port = BindAnyPort(*receiver);
  auto gone = Create(XSocket::X_SOCK_DGRAM);
  const uint16_t gone_port = BindAnyPort(*gone);
  gone->Close();

  REQUIRE(SendTo(*receiver, gone_port) == 3);
  // Time for the host's "port unreachable".
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  auto sender = Create(XSocket::X_SOCK_DGRAM);
  REQUIRE(SendTo(*sender, port) == 3);
  REQUIRE(WaitFor(*receiver, false));
  uint8_t data[8];
  CHECK(receiver->RecvFrom(data, sizeof(data), 0, nullptr, nullptr) == 3);
}

TEST_CASE("SOL_SOCKET options reach the host by their Winsock numbers", "[net]") {
  HostSockets host;
  auto stream = Create(XSocket::X_SOCK_STREAM);
  CHECK(Get(*stream, kSocketLevel, 0x1008) == 1);  // SO_TYPE

  // LINGER is two 16-bit values: on, and 5 seconds.
  REQUIRE(Set(*stream, kSocketLevel, 0x0080, 0x00010005) == X_STATUS_SUCCESS);
  CHECK(HostGet<linger>(*stream, SOL_SOCKET, SO_LINGER).l_onoff != 0);
  CHECK(HostGet<linger>(*stream, SOL_SOCKET, SO_LINGER).l_linger == 5);
  CHECK(Get(*stream, kSocketLevel, 0x0080) == 0x00010005);
  CHECK(Get(*stream, kSocketLevel, ~0x0080u) == 0);
  // On with 0 seconds drops the connection when the socket is closed.
  REQUIRE(Set(*stream, kSocketLevel, 0x0080, 0x00010000) == X_STATUS_SUCCESS);
  CHECK(HostGet<linger>(*stream, SOL_SOCKET, SO_LINGER).l_onoff != 0);
  CHECK(HostGet<linger>(*stream, SOL_SOCKET, SO_LINGER).l_linger == 0);
  // SO_DONTLINGER
  REQUIRE(Set(*stream, kSocketLevel, ~0x0080u, 1) == X_STATUS_SUCCESS);
  CHECK(HostGet<linger>(*stream, SOL_SOCKET, SO_LINGER).l_onoff == 0);
  CHECK(Get(*stream, kSocketLevel, ~0x0080u) == 1);

  // TCP_NODELAY
  REQUIRE(Set(*stream, 6, 1, 1) == X_STATUS_SUCCESS);
  CHECK(Get(*stream, 6, 1) != 0);

  auto datagram = Create(XSocket::X_SOCK_DGRAM);
  // SO_BROADCAST as a BOOL of one byte.
  uint8_t flag = 1;
  REQUIRE(datagram->SetOption(kSocketLevel, 0x0020, &flag, 1) == X_STATUS_SUCCESS);
  CHECK(HostGet<int>(*datagram, SOL_SOCKET, SO_BROADCAST) != 0);
  uint8_t bytes[4] = {0xCD, 0xCD, 0xCD, 0xCD};
  uint32_t size = 1;
  REQUIRE(datagram->GetOption(kSocketLevel, 0x0020, bytes, &size) == X_STATUS_SUCCESS);
  CHECK(size == 1);
  CHECK(bytes[0] != 0);
  CHECK(bytes[1] == 0xCD);
  REQUIRE(Set(*datagram, kSocketLevel, 0x0020, 0) == X_STATUS_SUCCESS);
  CHECK(Get(*datagram, kSocketLevel, 0x0020) == 0);

  // SO_RCVBUF: the host may round it up, Gears of War 2 got 512 bytes.
  REQUIRE(Set(*datagram, kSocketLevel, 0x1002, 0x20000) == X_STATUS_SUCCESS);
  CHECK(Get(*datagram, kSocketLevel, 0x1002) >= 0x20000);

  // SO_EXCLUSIVEADDRUSE, before the socket is bound.
  REQUIRE(Set(*datagram, kSocketLevel, ~0x0004u, 1) == X_STATUS_SUCCESS);
  CHECK(Get(*datagram, kSocketLevel, ~0x0004u) != 0);
}

TEST_CASE("IPPROTO_IP options have the console's numbers", "[net]") {
  HostSockets host;
  auto socket = Create(XSocket::X_SOCK_DGRAM);
  // IP_TTL
  REQUIRE(Set(*socket, kIpLevel, 7, 33) == X_STATUS_SUCCESS);
  CHECK(HostGet<int>(*socket, IPPROTO_IP, IP_TTL) == 33);
  CHECK(Get(*socket, kIpLevel, 7) == 33);
  for (uint32_t ttl : {0u, 256u}) {
    REQUIRE(XFAILED(Set(*socket, kIpLevel, 7, ttl)));
    CHECK(XSocket::LastHostError() == 10022);  // WSAEINVAL
  }
  // The DSCP
  uint8_t dscp = 0x2E;
  REQUIRE(socket->SetOption(kIpLevel, 0x64, &dscp, 1) == X_STATUS_SUCCESS);
  CHECK(Get(*socket, kIpLevel, 0x64) == 0x2E);
  dscp = 0x40;
  CHECK(XFAILED(socket->SetOption(kIpLevel, 0x64, &dscp, 1)));
  // Anything else, such as a number that is IP_TTL on a Windows host.
  REQUIRE(XFAILED(Set(*socket, kIpLevel, 4, 1)));
  CHECK(XSocket::LastHostError() == 10042);  // WSAENOPROTOOPT
  CHECK(HostGet<int>(*socket, IPPROTO_IP, IP_TTL) == 33);
}

TEST_CASE("A title joins and leaves multicast groups", "[net]") {
  HostSockets host;
  // The memberships are the title's whatever the host's network can do.
  NetLan lan(false);
  auto socket = Create(XSocket::X_SOCK_DGRAM);
  std::array<rex::be<uint32_t>, 2> request;
  request[0] = 0xEFFF0101;  // 239.255.1.1
  request[1] = 0;
  CHECK(XFAILED(socket->SetOption(kIpLevel, 6, request.data(), 8)));
  CHECK(XSocket::LastHostError() == 10022);
  CHECK(socket->SetOption(kIpLevel, 5, request.data(), 8) == X_STATUS_SUCCESS);
  CHECK(socket->SetOption(kIpLevel, 5, request.data(), 8) == X_STATUS_SUCCESS);
  CHECK(socket->SetOption(kIpLevel, 6, request.data(), 8) == X_STATUS_SUCCESS);
  CHECK(XFAILED(socket->SetOption(kIpLevel, 6, request.data(), 8)));

  auto stream = Create(XSocket::X_SOCK_STREAM);
  CHECK(XFAILED(stream->SetOption(kIpLevel, 5, request.data(), 8)));
  CHECK(XSocket::LastHostError() == 10042);
}

TEST_CASE("Connections to a privileged port are made by the title's port", "[net]") {
  HostSockets host;
  NetLan lan(true);
  auto listener = Create(XSocket::X_SOCK_STREAM);
  uint16_t port = 0;
  for (uint16_t candidate = 860; candidate < 880 && !port; ++candidate) {
    N_XSOCKADDR_IN address = Address(kLoopback, candidate);
    if (listener->Bind(&address, sizeof(address)) == X_STATUS_SUCCESS) {
      port = candidate;
    }
  }
  REQUIRE(port != 0);
  CHECK(OwnPort(*listener) == port);
  REQUIRE(listener->Listen(1) == X_STATUS_SUCCESS);

  auto client = Create(XSocket::X_SOCK_STREAM);
  REQUIRE(Connect(*client, kLoopback, port) == X_STATUS_SUCCESS);
  N_XSOCKADDR name;
  int size = sizeof(name);
  REQUIRE(client->GetPeerName(&name, &size) == X_STATUS_SUCCESS);
  CHECK(size == sizeof(name));
  CHECK(name.address_family == 2);
  CHECK(Ip(name) == kLoopback);
  CHECK(Port(name) == port);

  REQUIRE(WaitFor(*listener, false));
  size = sizeof(name);
  auto accepted = listener->Accept(&name, &size);
  REQUIRE(accepted);
  // The peer closed: sends end in an error, and do not end the process.
  client->Close();
  const uint8_t data[4] = {};
  int sent = 0;
  for (int i = 0; i < 200 && sent >= 0; ++i) {
    sent = accepted->Send(data, sizeof(data), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(sent == -1);
}

TEST_CASE("With net_lan off no connection leaves this machine", "[net]") {
  HostSockets host;
  NetLan lan(false);
  auto listener = Create(XSocket::X_SOCK_STREAM);
  const uint16_t port = BindAnyPort(*listener);
  REQUIRE(listener->Listen(1) == X_STATUS_SUCCESS);

  // A documentation address (RFC 5737): refused at once, without a try.
  for (auto type : {XSocket::X_SOCK_STREAM, XSocket::X_SOCK_DGRAM}) {
    auto client = Create(type);
    REQUIRE(XFAILED(Connect(*client, 0xC0000201, 3074)));
    CHECK(XSocket::LastHostError() == 10051);  // WSAENETUNREACH
  }
  auto client = Create(XSocket::X_SOCK_STREAM);
  CHECK(Connect(*client, kLoopback, port) == X_STATUS_SUCCESS);
}
