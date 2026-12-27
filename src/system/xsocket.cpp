/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <optional>

#include <rex/cvar.h>
#include <rex/kernel/xam/module.h>
#include <rex/memory/utils.h>
#include <rex/platform.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xsocket.h>
// #include <rex/system/xnet.h>

#include <rex/net/socket.h>

REXCVAR_DEFINE_BOOL(net_lan, true, "Network",
                    "Networking for system link / LAN play. Off: every socket the title binds to "
                    "all interfaces is bound to the loopback address (127.0.0.1) instead, so local "
                    "sockets still work, nothing listens on the network and Windows asks no "
                    "firewall question. Datagrams to other addresses are dropped and connections to "
                    "them refused");

// Standard socket types used by Xbox API emulation
#if REX_PLATFORM_WIN32
#include <WinSock2.h>

#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

namespace rex::system {

namespace {

constexpr uint32_t kWsaFault = 10014;
constexpr uint32_t kWsaInvalid = 10022;
constexpr uint32_t kWsaWouldBlock = 10035;
constexpr uint32_t kWsaNotSocket = 10038;
constexpr uint32_t kWsaNoProtocolOption = 10042;
constexpr uint32_t kWsaNotSupported = 10045;
constexpr uint32_t kWsaNetUnreachable = 10051;
constexpr uint32_t kWsaShutdown = 10058;
constexpr uint32_t kWsaCancelled = 10103;

#if !REX_PLATFORM_WIN32
uint32_t WsaErrorFromErrno(int error) {
  switch (error) {
    case 0: return 0;
    case EAGAIN: return kWsaWouldBlock;
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK: return kWsaWouldBlock;
#endif
    case EINTR: return kWsaWouldBlock;
    // A connection being made: Winsock has one error for "not now".
    case EINPROGRESS: return kWsaWouldBlock;
    case EBADF: case ENOTSOCK: return kWsaNotSocket;
    case EACCES: case EPERM: return 10013;
    case EFAULT: return kWsaFault;
    case EMFILE: case ENFILE: return 10024;
    case EALREADY: return 10037;
    case EDESTADDRREQ: return 10039;
    case EMSGSIZE: return 10040;
    case EPROTOTYPE: return 10041;
    case ENOPROTOOPT: return kWsaNoProtocolOption;
    case EPROTONOSUPPORT: return 10043;
    case EOPNOTSUPP: return kWsaNotSupported;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return kWsaNetUnreachable;
    case ENETRESET: return 10052;
    case ECONNABORTED: return 10053;
    case ECONNRESET: return 10054;
    case ENOBUFS: case ENOMEM: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case EPIPE: return kWsaShutdown;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTDOWN: return 10064;
    case EHOSTUNREACH: return 10065;
    default: return kWsaInvalid;
  }
}
#endif

// Fails a call the host was not asked to make, for XSocket::LastHostError.
void SetHostError(uint32_t wsa_error) {
#if REX_PLATFORM_WIN32
  WSASetLastError(static_cast<int>(wsa_error));
#else
  switch (wsa_error) {
    case kWsaFault: errno = EFAULT; break;
    case kWsaNoProtocolOption: errno = ENOPROTOOPT; break;
    case kWsaNetUnreachable: errno = ENETUNREACH; break;
    default: errno = EINVAL; break;
  }
#endif
}

X_STATUS FailWith(uint32_t wsa_error) {
  SetHostError(wsa_error);
  return X_STATUS_UNSUCCESSFUL;
}

// Titles use Winsock's numbers, which only a Windows host shares.
constexpr uint32_t kGuestSocketLevel = 0xFFFF;  // SOL_SOCKET
constexpr uint32_t kGuestIpLevel = 0;           // IPPROTO_IP
constexpr uint32_t kGuestIoNonBlocking = 0x8004667E;  // FIONBIO

// A send on a connection the peer closed is an error, not a signal that ends the
// process.
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

struct HostOption {
  enum class Kind {
    kInteger,     // int or BOOL
    kLinger,      // LINGER: two 16-bit values
    kDontLinger,  // the BOOL opposite of LINGER's first value
    kExclusive,   // SO_EXCLUSIVEADDRUSE, how a POSIX host always binds
    kTimeout,     // milliseconds
    kError,       // an error number
  };
  int level;
  int name;
  Kind kind = Kind::kInteger;
};

std::optional<HostOption> FindHostOption(uint32_t level, uint32_t name) {
  if (level == IPPROTO_TCP && name == 1) {
    return HostOption{IPPROTO_TCP, TCP_NODELAY};
  }
  if (level != kGuestSocketLevel) {
    return std::nullopt;
  }
  using Kind = HostOption::Kind;
  switch (name) {
    case 0x0002: return HostOption{SOL_SOCKET, SO_ACCEPTCONN};
    case 0x0004: return HostOption{SOL_SOCKET, SO_REUSEADDR};
    case 0x0008: return HostOption{SOL_SOCKET, SO_KEEPALIVE};
    case 0x0010: return HostOption{SOL_SOCKET, SO_DONTROUTE};
    case 0x0020: return HostOption{SOL_SOCKET, SO_BROADCAST};
    case 0x0080: return HostOption{SOL_SOCKET, SO_LINGER, Kind::kLinger};
    case ~0x0080u: return HostOption{SOL_SOCKET, SO_LINGER, Kind::kDontLinger};
#if REX_PLATFORM_WIN32
    case ~0x0004u: return HostOption{SOL_SOCKET, SO_EXCLUSIVEADDRUSE};
#else
    case ~0x0004u: return HostOption{SOL_SOCKET, 0, Kind::kExclusive};
#endif
    case 0x0100: return HostOption{SOL_SOCKET, SO_OOBINLINE};
    case 0x1001: return HostOption{SOL_SOCKET, SO_SNDBUF};
    case 0x1002: return HostOption{SOL_SOCKET, SO_RCVBUF};
    case 0x1005: return HostOption{SOL_SOCKET, SO_SNDTIMEO, Kind::kTimeout};
    case 0x1006: return HostOption{SOL_SOCKET, SO_RCVTIMEO, Kind::kTimeout};
    case 0x1007: return HostOption{SOL_SOCKET, SO_ERROR, Kind::kError};
    case 0x1008: return HostOption{SOL_SOCKET, SO_TYPE};
    default: return std::nullopt;
  }
}

template <typename T>
bool SetHostOption(uint64_t handle, int level, int name, const T& value) {
  return setsockopt(handle, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
}

template <typename T>
bool GetHostOption(uint64_t handle, int level, int name, T& value) {
  // Zeroed first: Windows writes some BOOLs as a single byte.
  value = {};
  socklen_t size = sizeof(value);
  return getsockopt(handle, level, name, reinterpret_cast<char*>(&value), &size) == 0;
}

// An option's value: a big-endian DWORD, or a BOOL in the first byte of a
// shorter one (xenia-edge 341678e35).
uint32_t LoadOptionValue(const void* value, uint32_t size) {
  return size < sizeof(uint32_t) ? *static_cast<const uint8_t*>(value)
                                 : rex::memory::load_and_swap<uint32_t>(value);
}

void StoreOptionValue(void* out, uint32_t* size, uint32_t value) {
  if (*size < sizeof(uint32_t)) {
    *static_cast<uint8_t*>(out) = static_cast<uint8_t>(value);
    *size = 1;
    return;
  }
  rex::memory::store_and_swap<uint32_t>(out, value);
  *size = sizeof(uint32_t);
}

// A machine of the same network rather than a server on the internet.
constexpr bool IsLocalAddress(uint32_t address) {
  return (address >> 24) == 127 || (address >> 24) == 10 || (address >> 20) == 0xAC1 ||
         (address >> 16) == 0xC0A8 || (address >> 16) == 0xA9FE;
}

// A host address as a title has it: a port that Bind moved is the title's again.
N_XSOCKADDR GuestName(const sockaddr_in& host) {
  N_XSOCKADDR name;
  std::memset(name.sa_data, 0, sizeof(name.sa_data));
  name.address_family = host.sin_family;
  const uint16_t port = htons(XSocket::GuestPortFromHost(ntohs(host.sin_port)));
  std::memcpy(name.sa_data, &port, sizeof(port));
  std::memcpy(name.sa_data + sizeof(port), &host.sin_addr, sizeof(host.sin_addr));
  return name;
}

}  // namespace

uint32_t XSocket::LastHostError() {
#if REX_PLATFORM_WIN32
  return static_cast<uint32_t>(WSAGetLastError());
#else
  return WsaErrorFromErrno(errno);
#endif
}

XSocket::XSocket(KernelState* kernel_state) : XObject(kernel_state, kObjectType) {}

XSocket::XSocket(KernelState* kernel_state, uint64_t native_handle)
    : XObject(kernel_state, kObjectType), native_handle_(native_handle) {}

XSocket::~XSocket() {
  Close();
}

X_STATUS XSocket::Initialize(AddressFamily af, Type type, Protocol proto) {
  af_ = af;
  type_ = type;
  proto_ = proto;

  if (proto == Protocol::X_IPPROTO_VDP) {
    // VDP is a layer on top of UDP.
    proto = Protocol::X_IPPROTO_UDP;
  }

  native_handle_ = socket(af, type, proto);
  if (native_handle_ == -1) {
    return X_STATUS_UNSUCCESSFUL;
  }
  PrepareHostSocket();

  return X_STATUS_SUCCESS;
}

void XSocket::PrepareHostSocket() {
#if REX_PLATFORM_WIN32
  if (type_ == X_SOCK_DGRAM) {
    // Otherwise a datagram to a port nobody has open makes the next receive fail
    // with WSAECONNRESET, as if a datagram socket had a connection to lose: a
    // title that calls its peers in turn stops reading when one leaves.
    constexpr DWORD kUdpConnectionReset = _WSAIOW(IOC_VENDOR, 12);  // SIO_UDP_CONNRESET
    BOOL report = FALSE;
    DWORD size = 0;
    WSAIoctl(native_handle_, kUdpConnectionReset, &report, sizeof(report), nullptr, 0, &size,
             nullptr, nullptr);
  }
#elif defined(SO_NOSIGPIPE)
  // Where send has no flag for it (kSendFlags).
  SetHostOption(native_handle_, SOL_SOCKET, SO_NOSIGPIPE, int(1));
#endif
}

X_STATUS XSocket::Close() {
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  if (datagram_worker_.joinable()) {
    {
      std::lock_guard lock(datagram_mutex_);
      datagram_worker_.request_stop();
    }
    datagram_condition_.notify_all();
    datagram_worker_.join();
  }
  CancelDatagramReceivesLocked();
  if (native_handle_ == uint64_t(-1)) {
    return X_STATUS_SUCCESS;
  }

  int ret = rex::net::socket_close(native_handle_);
  native_handle_ = -1;
  if (ret != 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

// The guest reads and writes socket option values and the ioctlsocket argument
// big-endian; the 4-byte ones (integers and BOOLs) are swapped for the host.
// Gears of War 2 asked for 128 KiB buffers with SO_SNDBUF/SO_RCVBUF and got
// 512 bytes (upstream issue #512).
X_STATUS XSocket::GetOption(uint32_t level, uint32_t optname, void* optval_ptr, uint32_t* optlen) {
  if (level == kGuestSocketLevel && (optname == 0x5801 || optname == 0x5802)) {
    if (!optval_ptr || !optlen || *optlen < sizeof(uint32_t)) {
      SetHostError(kWsaFault);
      return X_STATUS_INVALID_PARAMETER;
    }
    const bool value = (optname == 0x5801 ? option_5801_ : option_5802_).load();
    rex::memory::store_and_swap<uint32_t>(optval_ptr, value ? 1u : 0u);
    *optlen = sizeof(uint32_t);
    return X_STATUS_SUCCESS;
  }
  if (!optval_ptr || !optlen || !*optlen) {
    return FailWith(kWsaFault);
  }
  if (level == kGuestIpLevel) {
    return GetIpOption(optname, optval_ptr, optlen);
  }

  if (const auto option = FindHostOption(level, optname)) {
    uint32_t value = 0;
    bool read = true;
    switch (option->kind) {
      case HostOption::Kind::kInteger:
      case HostOption::Kind::kError: {
        int host_value;
        read = GetHostOption(native_handle_, option->level, option->name, host_value);
        value = static_cast<uint32_t>(host_value);
#if !REX_PLATFORM_WIN32
        if (option->kind == HostOption::Kind::kError) {
          value = WsaErrorFromErrno(host_value);
        }
#endif
        break;
      }
      case HostOption::Kind::kLinger:
      case HostOption::Kind::kDontLinger: {
        linger host_value;
        read = GetHostOption(native_handle_, option->level, option->name, host_value);
        if (option->kind == HostOption::Kind::kDontLinger) {
          value = host_value.l_onoff ? 0 : 1;
        } else if (*optlen < sizeof(uint32_t)) {
          return FailWith(kWsaFault);
        } else {
          // Two big-endian 16-bit values, on in the first.
          value = (host_value.l_onoff ? 1u : 0u) << 16 | uint16_t(host_value.l_linger);
        }
        break;
      }
      case HostOption::Kind::kExclusive:
        value = exclusive_address_.load();
        break;
      case HostOption::Kind::kTimeout: {
#if REX_PLATFORM_WIN32
        DWORD host_value;
        read = GetHostOption(native_handle_, option->level, option->name, host_value);
        value = host_value;
#else
        timeval host_value;
        read = GetHostOption(native_handle_, option->level, option->name, host_value);
        value = static_cast<uint32_t>(host_value.tv_sec * 1000 + host_value.tv_usec / 1000);
#endif
        break;
      }
    }
    if (!read) {
      return X_STATUS_UNSUCCESSFUL;
    }
    StoreOptionValue(optval_ptr, optlen, value);
    return X_STATUS_SUCCESS;
  }

#if !REX_PLATFORM_WIN32
  if (level == kGuestSocketLevel) {
    return FailWith(kWsaNoProtocolOption);
  }
#endif
  socklen_t native_len = static_cast<socklen_t>(*optlen);
  int ret = getsockopt(native_handle_, level, optname, static_cast<char*>(optval_ptr), &native_len);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }
  if (native_len == sizeof(uint32_t)) {
    uint32_t host_value;
    std::memcpy(&host_value, optval_ptr, sizeof(host_value));
    rex::memory::store_and_swap<uint32_t>(optval_ptr, host_value);
  }
  *optlen = static_cast<uint32_t>(native_len);
  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::SetOption(uint32_t level, uint32_t optname, void* optval_ptr, uint32_t optlen) {
  if (level == kGuestSocketLevel && (optname == 0x5801 || optname == 0x5802)) {
    if (!optval_ptr || optlen < sizeof(uint32_t)) {
      SetHostError(kWsaFault);
      return X_STATUS_INVALID_PARAMETER;
    }
    (optname == 0x5801 ? option_5801_ : option_5802_)
        .store(rex::memory::load_and_swap<uint32_t>(optval_ptr) != 0);
    return X_STATUS_SUCCESS;
  }
  if (!optval_ptr || !optlen) {
    return FailWith(kWsaFault);
  }
  if (level == kGuestIpLevel) {
    return SetIpOption(optname, optval_ptr, optlen);
  }

  if (const auto option = FindHostOption(level, optname)) {
    const uint32_t value = LoadOptionValue(optval_ptr, optlen);
    bool set = true;
    switch (option->kind) {
      case HostOption::Kind::kInteger:
        set = SetHostOption(native_handle_, option->level, option->name, static_cast<int>(value));
        break;
      case HostOption::Kind::kLinger:
      case HostOption::Kind::kDontLinger: {
        linger host_value;
        if (option->kind == HostOption::Kind::kLinger) {
          if (optlen < sizeof(uint32_t)) {
            return FailWith(kWsaFault);
          }
          // Swapped as one 32-bit value, the two changed places: a title that
          // asked to drop a connection at once (on, 0 seconds) did not get it.
          host_value.l_onoff = (value >> 16) ? 1 : 0;
          host_value.l_linger = static_cast<uint16_t>(value);
        } else {
          if (!GetHostOption(native_handle_, option->level, option->name, host_value)) {
            return X_STATUS_UNSUCCESSFUL;
          }
          host_value.l_onoff = value ? 0 : 1;
        }
        set = SetHostOption(native_handle_, option->level, option->name, host_value);
        break;
      }
      case HostOption::Kind::kExclusive:
        exclusive_address_.store(value != 0);
        break;
      case HostOption::Kind::kTimeout: {
#if REX_PLATFORM_WIN32
        const DWORD host_value = value;
#else
        timeval host_value = {};
        host_value.tv_sec = value / 1000;
        host_value.tv_usec = value % 1000 * 1000;
#endif
        set = SetHostOption(native_handle_, option->level, option->name, host_value);
        break;
      }
      case HostOption::Kind::kError:
        return FailWith(kWsaNoProtocolOption);
    }
    if (!set) {
      return X_STATUS_UNSUCCESSFUL;
    }
    if (level == kGuestSocketLevel && optname == 0x0020) {
      broadcast_socket_ = value != 0;
    }
    return X_STATUS_SUCCESS;
  }

#if !REX_PLATFORM_WIN32
  if (level == kGuestSocketLevel) {
    return FailWith(kWsaNoProtocolOption);
  }
#endif
  char* value = static_cast<char*>(optval_ptr);
  uint32_t host_value;
  if (optlen == sizeof(host_value)) {
    host_value = rex::memory::load_and_swap<uint32_t>(optval_ptr);
    value = reinterpret_cast<char*>(&host_value);
  }
  if (setsockopt(native_handle_, level, optname, value, optlen) < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }
  return X_STATUS_SUCCESS;
}

// The console's IPPROTO_IP options have Winsock 1's numbers. Winsock 2 and
// POSIX hosts gave them to others: IP_TTL is a multicast option on Windows. The
// rest are refused on the console as well (xenia-edge 1198c6bbc).
X_STATUS XSocket::SetIpOption(uint32_t optname, const void* optval_ptr, uint32_t optlen) {
  const uint32_t value = LoadOptionValue(optval_ptr, optlen);
  switch (optname) {
    case 7:  // IP_TTL
      if (optlen != sizeof(uint32_t) || !value || value > 0xFF) {
        return FailWith(kWsaInvalid);
      }
      return SetHostOption(native_handle_, IPPROTO_IP, IP_TTL, static_cast<int>(value))
                 ? X_STATUS_SUCCESS
                 : X_STATUS_UNSUCCESSFUL;
    case 0x64:  // The DSCP, the upper six bits of the TOS byte
      if (optlen != 1 || value > 0x3F) {
        return FailWith(kWsaInvalid);
      }
      ip_dscp_.store(static_cast<uint8_t>(value));
      // Only a priority: a host that refuses it changes nothing for the title.
      SetHostOption(native_handle_, IPPROTO_IP, IP_TOS, static_cast<int>(value << 2));
      return X_STATUS_SUCCESS;
    case 5:  // IP_ADD_MEMBERSHIP
    case 6:  // IP_DROP_MEMBERSHIP
      if (type_ != X_SOCK_DGRAM) {
        return FailWith(kWsaNoProtocolOption);
      }
      if (optlen < sizeof(uint32_t)) {
        return FailWith(kWsaFault);
      }
      // The group comes first; the console has one network interface.
      return SetMulticastGroup(optname == 5, value);
    default:
      return FailWith(kWsaNoProtocolOption);
  }
}

X_STATUS XSocket::GetIpOption(uint32_t optname, void* optval_ptr, uint32_t* optlen) {
  if (optname == 0x64) {
    StoreOptionValue(optval_ptr, optlen, ip_dscp_.load());
    return X_STATUS_SUCCESS;
  }
  if (optname != 7) {
    return FailWith(kWsaNoProtocolOption);
  }
  int host_value;
  if (!GetHostOption(native_handle_, IPPROTO_IP, IP_TTL, host_value)) {
    return X_STATUS_UNSUCCESSFUL;
  }
  StoreOptionValue(optval_ptr, optlen, static_cast<uint32_t>(host_value));
  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::SetMulticastGroup(bool join, uint32_t group) {
  std::lock_guard lock(datagram_mutex_);
  const auto it = std::find(multicast_groups_.begin(), multicast_groups_.end(), group);
  if (join == (it != multicast_groups_.end())) {
    // Joining twice is fine, leaving a group never joined is not.
    return join ? X_STATUS_SUCCESS : FailWith(kWsaInvalid);
  }
  if (join) {
    multicast_groups_.push_back(group);
  } else {
    multicast_groups_.erase(it);
  }
  if (!REXCVAR_GET(net_lan)) {
    return X_STATUS_SUCCESS;
  }
  ip_mreq request = {};
  request.imr_multiaddr.s_addr = htonl(group);
  request.imr_interface.s_addr = htonl(INADDR_ANY);
  if (!SetHostOption(native_handle_, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
                     request)) {
    // A machine without a network: the console's title is in a group of one.
    const uint32_t error = LastHostError();
    REXSYS_WARN("XSocket: the host did not {} multicast group {:08X}: {}",
                join ? "join" : "leave", group, error);
  }
  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::IOControl(uint32_t cmd, uint8_t* arg_ptr) {
  if (!arg_ptr) {
    return FailWith(kWsaFault);
  }
  // The argument is one u_long, read (FIONBIO) or written (FIONREAD).
  const uint32_t guest_arg = rex::memory::load_and_swap<uint32_t>(arg_ptr);
  uint32_t host_arg = guest_arg;
  int ret = rex::net::socket_ioctl(native_handle_, cmd, reinterpret_cast<uint8_t*>(&host_arg));
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }
  if (cmd == kGuestIoNonBlocking) {
    nonblocking_.store(guest_arg != 0);
  }
  rex::memory::store_and_swap<uint32_t>(arg_ptr, host_arg);

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Connect(N_XSOCKADDR* name, int name_len) {
  if (!name || name_len < static_cast<int>(sizeof(sockaddr_in))) {
    return FailWith(kWsaFault);
  }
  if (name->address_family != X_AF_INET) {
    // AF_UNSPEC takes a datagram socket's peer away; the rest the host refuses.
    return connect(native_handle_, reinterpret_cast<sockaddr*>(name), name_len) < 0
               ? X_STATUS_UNSUCCESSFUL
               : X_STATUS_SUCCESS;
  }

  uint16_t port;
  sockaddr_in host = {};
  host.sin_family = AF_INET;
  std::memcpy(&port, name->sa_data, sizeof(port));
  std::memcpy(&host.sin_addr, name->sa_data + sizeof(port), sizeof(host.sin_addr));
  const uint32_t address = ntohl(host.sin_addr.s_addr);
  if (!REXCVAR_GET(net_lan)) {
    if ((address >> 24) != 127) {
      return FailWith(kWsaNetUnreachable);
    }
    BindToLoopbackIfUnbound();
  }
  // Another title bound a privileged port 10000 up (Bind). A server on the
  // internet did not.
  port = ntohs(port);
  if (type_ == X_SOCK_DGRAM || IsLocalAddress(address)) {
    port = HostPortForBind(port);
  }
  host.sin_port = htons(port);
  if (connect(native_handle_, reinterpret_cast<sockaddr*>(&host), sizeof(host)) < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Bind(N_XSOCKADDR_IN* name, int name_len) {
  // net_lan off: a socket bound to every interface is bound to the loopback
  // address instead (the caller's copy of the guest's address is changed).
  if (!REXCVAR_GET(net_lan) && name && name->sin_family == AF_INET && name->sin_addr == 0) {
    // be<> stores it in network order.
    name->sin_addr = uint32_t(INADDR_LOOPBACK);
  }
  // be<> holds the port in network order; read and written as a number.
  if (name) {
    const uint16_t port = name->sin_port;
    const uint16_t host_port = HostPortForBind(port);
    if (host_port != port) {
      name->sin_port = host_port;
      REXSYS_WARN("XSocket::Bind: port {} needs privileges, bound to port {}", port, host_port);
    }
  }
  int ret = bind(native_handle_, (sockaddr*)name, name_len);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  bound_ = true;
  bound_port_ = name->sin_port;

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Listen(int backlog) {
  int ret = listen(native_handle_, backlog);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

object_ref<XSocket> XSocket::Accept(N_XSOCKADDR* name, int* name_len) {
  sockaddr_in host = {};
  socklen_t host_len = sizeof(host);
  uintptr_t ret = accept(native_handle_, reinterpret_cast<sockaddr*>(&host), &host_len);
  if (ret == -1) {
    if (name) {
      std::memset(name, 0, *name_len);
    }
    *name_len = 0;
    return nullptr;
  }

  // name is optional; never copy more than the caller's buffer holds.
  if (name) {
    const N_XSOCKADDR peer = GuestName(host);
    *name_len = std::min(*name_len, static_cast<int>(sizeof(peer)));
    std::memcpy(name, &peer, *name_len);
  }

  // Create a kernel object to represent the new socket, and copy parameters
  // over.
  auto socket = object_ref<XSocket>(new XSocket(kernel_state_, ret));
  socket->af_ = af_;
  socket->type_ = type_;
  socket->proto_ = proto_;
  socket->PrepareHostSocket();
  // A Winsock connection does not block if its listener does not; a POSIX
  // host's may, and the title would hang in its first receive.
  if (nonblocking_.load()) {
    uint32_t enable = 1;
    rex::net::socket_ioctl(ret, kGuestIoNonBlocking, reinterpret_cast<uint8_t*>(&enable));
    socket->nonblocking_.store(true);
  }

  return socket;
}

X_STATUS XSocket::GetSockName(N_XSOCKADDR* name, int* name_len) {
  sockaddr_in host = {};
  socklen_t host_len = sizeof(host);
  if (getsockname(native_handle_, reinterpret_cast<sockaddr*>(&host), &host_len) < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }
  const N_XSOCKADDR own = GuestName(host);
  std::memcpy(name, &own, std::min(*name_len, static_cast<int>(sizeof(own))));
  *name_len = static_cast<int>(sizeof(own));
  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::GetPeerName(N_XSOCKADDR* name, int* name_len) {
  sockaddr_in host = {};
  socklen_t host_len = sizeof(host);
  if (getpeername(native_handle_, reinterpret_cast<sockaddr*>(&host), &host_len) < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }
  const N_XSOCKADDR peer = GuestName(host);
  std::memcpy(name, &peer, std::min(*name_len, static_cast<int>(sizeof(peer))));
  *name_len = static_cast<int>(sizeof(peer));
  return X_STATUS_SUCCESS;
}

int XSocket::TimedResult(int result) const {
#if !REX_PLATFORM_WIN32
  // SO_RCVTIMEO or SO_SNDTIMEO ran out: only then does a blocking call end so.
  if (result < 0 && !nonblocking_.load() && (errno == EAGAIN || errno == EWOULDBLOCK)) {
    errno = ETIMEDOUT;
  }
#endif
  return result;
}

int XSocket::Shutdown(int how) {
  if (type_ == X_SOCK_DGRAM && how != 1) {
    auto global_lock = rex::thread::global_critical_region::AcquireDirect();
    {
      std::lock_guard lock(datagram_mutex_);
      receive_shutdown_ = true;
    }
    CancelDatagramReceivesLocked();
  }
  return shutdown(native_handle_, how);
}

bool XSocket::HasLocalPort() {
  if (bound_seen_.load(std::memory_order_relaxed)) {
    return true;
  }
  sockaddr_in host = {};
  socklen_t host_len = sizeof(host);
  if (getsockname(native_handle_, reinterpret_cast<sockaddr*>(&host), &host_len) != 0 ||
      host.sin_port == 0) {
    return false;
  }
  bound_seen_.store(true, std::memory_order_relaxed);
  return true;
}

void XSocket::BindToLoopbackIfUnbound() {
  if (HasLocalPort()) {
    return;
  }
  sockaddr_in loopback = {};
  loopback.sin_family = AF_INET;
  loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  // A failure leaves the socket as it was: the send that follows reports it.
  bind(native_handle_, reinterpret_cast<sockaddr*>(&loopback), sizeof(loopback));
}

bool XSocket::UnboundDatagramReceive() {
  if (type_ != X_SOCK_DGRAM || HasLocalPort()) {
    return false;
  }
  SetHostError(kWsaInvalid);
  return true;
}

int XSocket::Recv(uint8_t* buf, uint32_t buf_len, uint32_t flags) {
  std::lock_guard lock(receive_mutex_);
  if (UnboundDatagramReceive()) {
    return -1;
  }
  return TimedResult(recv(native_handle_, reinterpret_cast<char*>(buf), buf_len, flags));
}

int XSocket::RecvFrom(uint8_t* buf, uint32_t buf_len, uint32_t flags, N_XSOCKADDR_IN* from,
                      uint32_t* from_len) {
  std::lock_guard lock(receive_mutex_);
  // Pop from secure packets first
  // TODO(DrChat): Enable when I commit XNet
  /*
  {
    std::lock_guard<std::mutex> lock(incoming_packet_mutex_);
    if (incoming_packets_.size()) {
      packet* pkt = (packet*)incoming_packets_.front();
      int data_len = pkt->data_len;
      std::memcpy(buf, pkt->data, std::min((uint32_t)pkt->data_len, buf_len));

      from->sin_family = 2;
      from->sin_addr = pkt->src_ip;
      from->sin_port = pkt->src_port;

      incoming_packets_.pop();
      uint8_t* pkt_ui8 = (uint8_t*)pkt;
      delete[] pkt_ui8;

      return data_len;
    }
  }
  */

  if (UnboundDatagramReceive()) {
    return -1;
  }

  sockaddr_in nfrom{};
  socklen_t nfromlen = sizeof(sockaddr_in);
  int ret = TimedResult(recvfrom(native_handle_, reinterpret_cast<char*>(buf), buf_len, flags,
                                 (sockaddr*)&nfrom, &nfromlen));
  if (ret >= 0 && from) {
    from->sin_family = nfrom.sin_family;
    from->sin_addr = ntohl(nfrom.sin_addr.s_addr);  // BE <- BE
    from->sin_port = GuestPortFromHost(ntohs(nfrom.sin_port));
    std::memset(from->x_sin_zero, 0, sizeof(from->x_sin_zero));
  }

  if (ret >= 0 && from_len) {
    *from_len = nfromlen;
  }

  return ret;
}

uint32_t XSocket::ReadDatagram(uint32_t flags, std::vector<uint8_t>& data, XSOCKADDR_IN& source,
                               bool poll_only) {
  // A queued receive may coexist with a synchronous guest receive. Never
  // wait for its lock on the worker, so closing the socket can always join it.
  std::unique_lock lock(receive_mutex_, std::defer_lock);
  if (poll_only) {
    if (!lock.try_lock()) {
      return kWsaWouldBlock;
    }
#if REX_PLATFORM_WIN32
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(static_cast<SOCKET>(native_handle_), &read_set);
    timeval timeout{};
    const int ready = select(0, &read_set, nullptr, nullptr, &timeout);
#else
    pollfd fd{static_cast<int>(native_handle_), POLLIN, 0};
    const int ready = poll(&fd, 1, 0);
    flags |= MSG_DONTWAIT;
#endif
    if (ready <= 0) {
      return ready == 0 ? kWsaWouldBlock : LastHostError();
    }
  } else {
    lock.lock();
  }
  if (UnboundDatagramReceive()) {
    return kWsaInvalid;
  }
  // A full UDP datagram fits so truncation is handled identically on both hosts.
  data.resize(65536);
  sockaddr_in address{};
  socklen_t address_size = sizeof(address);
  const int count = recvfrom(native_handle_, reinterpret_cast<char*>(data.data()),
                             static_cast<int>(data.size()), flags,
                             reinterpret_cast<sockaddr*>(&address), &address_size);
  if (count < 0) {
    data.clear();
    return LastHostError();
  }
  data.resize(static_cast<size_t>(count));
  source = {};
  source.sin_family = address.sin_family;
  source.sin_port = GuestPortFromHost(ntohs(address.sin_port));
  source.sin_addr = ntohl(address.sin_addr.s_addr);
  return 0;
}

uint32_t XSocket::ReceiveDatagram(uint32_t flags, std::vector<uint8_t>& data, XSOCKADDR_IN& source) {
  if (native_handle_ == uint64_t(-1)) {
    return kWsaNotSocket;
  }
  if (type_ != X_SOCK_DGRAM) {
    return kWsaNotSupported;
  }
  return ReadDatagram(flags, data, source, false);
}

uint32_t XSocket::QueueDatagramReceive(uint32_t flags, const void* token,
                                       DatagramCompletion completion) {
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  std::lock_guard lock(datagram_mutex_);
  if (native_handle_ == uint64_t(-1)) {
    return kWsaNotSocket;
  }
  if (type_ != X_SOCK_DGRAM) {
    return kWsaNotSupported;
  }
  if (receive_shutdown_) {
    return kWsaShutdown;
  }
  if (UnboundDatagramReceive() || !token || !completion ||
      std::any_of(pending_datagrams_.begin(), pending_datagrams_.end(),
                  [&](const auto& pending) { return pending.token == token; })) {
    return kWsaInvalid;
  }
  pending_datagrams_.push_back({++next_datagram_id_, token, flags, std::move(completion)});
  if (!datagram_worker_.joinable()) {
    try {
      datagram_worker_ = std::jthread([this](std::stop_token stop) { DatagramWorker(stop); });
    } catch (const std::system_error&) {
      pending_datagrams_.pop_back();
      return 10055;  // WSAENOBUFS
    }
  }
  datagram_condition_.notify_one();
  return 0;
}

bool XSocket::IsDatagramReceivePending(const void* token) {
  std::lock_guard lock(datagram_mutex_);
  return std::any_of(pending_datagrams_.begin(), pending_datagrams_.end(),
                     [&](const auto& pending) { return pending.token == token; });
}

void XSocket::DatagramWorker(std::stop_token stop) {
  using namespace std::chrono_literals;
  std::vector<uint8_t> data;
  while (!stop.stop_requested()) {
    uint64_t id;
    uint32_t flags;
    {
      std::unique_lock lock(datagram_mutex_);
      datagram_condition_.wait(lock, [&] { return stop.stop_requested() || !pending_datagrams_.empty(); });
      if (stop.stop_requested()) {
        break;
      }
      id = pending_datagrams_.front().id;
      flags = pending_datagrams_.front().flags;
    }
    XSOCKADDR_IN source{};
    const uint32_t error = ReadDatagram(flags, data, source, true);
    if (error == kWsaWouldBlock || error == 10054 || error == 10061 || error == 10051 || error == 10065) {
      // ICMP errors belong to an earlier send; continue waiting for a datagram.
      std::unique_lock lock(datagram_mutex_);
      datagram_condition_.wait_for(lock, 5ms);
      continue;
    }
    // Close may join us while already holding this region (ObjectTable teardown).
    // Only try to acquire it, and abandon the work promptly if asked to stop.
    rex::thread::global_critical_region region;
    auto global_lock = region.TryAcquire();
    while (!global_lock.owns_lock() && !stop.stop_requested()) {
      std::this_thread::sleep_for(1ms);
      global_lock = region.TryAcquire();
    }
    if (stop.stop_requested()) {
      break;
    }
    DatagramCompletion completion;
    {
      std::lock_guard lock(datagram_mutex_);
      if (pending_datagrams_.empty() || pending_datagrams_.front().id != id) {
        continue;  // Cancelled during the host receive.
      }
      completion = std::move(pending_datagrams_.front().completion);
      pending_datagrams_.pop_front();
    }
    completion(error, data, source);
  }
}

void XSocket::CancelDatagramReceivesLocked() {
  std::deque<PendingDatagram> cancelled;
  {
    std::lock_guard lock(datagram_mutex_);
    cancelled.swap(pending_datagrams_);
  }
  const XSOCKADDR_IN source{};
  for (auto& pending : cancelled) {
    pending.completion(kWsaCancelled, {}, source);
  }
}

void XSocket::CancelDatagramReceives() {
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  CancelDatagramReceivesLocked();
}

int XSocket::Send(const uint8_t* buf, uint32_t buf_len, uint32_t flags) {
  return TimedResult(
      send(native_handle_, reinterpret_cast<const char*>(buf), buf_len, flags | kSendFlags));
}

int XSocket::SendTo(uint8_t* buf, uint32_t buf_len, uint32_t flags, N_XSOCKADDR_IN* to,
                    uint32_t to_len) {
  // Send 2 copies of the packet: One to XNet (for network security) and an
  // unencrypted copy for other Xenia hosts.
  // TODO(DrChat): Enable when I commit XNet.
  /*
  auto xam = kernel_state()->GetKernelModule<xam::XamModule>("xam.xex");
  auto xnet = xam->xnet();
  if (xnet) {
    xnet->SendPacket(this, to, buf, buf_len);
  }
  */

  if (!to) {
    return Send(buf, buf_len, flags);
  }

  const uint32_t address = to->sin_addr;
  if (type_ == X_SOCK_DGRAM && !REXCVAR_GET(net_lan)) {
    // Sent or dropped, the socket has a local port afterwards, as after any
    // send: a receive on it waits for data rather than failing.
    BindToLoopbackIfUnbound();
    if ((address >> 24) != 127) {
      // As if nobody had received it.
      return static_cast<int>(buf_len);
    }
  }

  // be<> fields read as numbers; the host's sockaddr_in is in network order. A
  // peer bound a privileged port 10000 up (Bind).
  sockaddr_in nto = {};
  nto.sin_family = to->sin_family;
  nto.sin_addr.s_addr = htonl(address);
  nto.sin_port = htons(HostPortForBind(to->sin_port));
  return TimedResult(sendto(native_handle_, reinterpret_cast<char*>(buf), buf_len,
                            flags | kSendFlags, reinterpret_cast<sockaddr*>(&nto),
                            static_cast<socklen_t>(std::min<size_t>(to_len, sizeof(nto)))));
}

bool XSocket::QueuePacket(uint32_t src_ip, uint16_t src_port, const uint8_t* buf, size_t len) {
  packet* pkt = reinterpret_cast<packet*>(new uint8_t[sizeof(packet) + len]);
  pkt->src_ip = src_ip;
  pkt->src_port = src_port;

  pkt->data_len = (uint16_t)len;
  std::memcpy(pkt->data, buf, len);

  std::lock_guard<std::mutex> lock(incoming_packet_mutex_);
  incoming_packets_.push((uint8_t*)pkt);

  // TODO: Limit on number of incoming packets?
  return true;
}

}  // namespace rex::system
