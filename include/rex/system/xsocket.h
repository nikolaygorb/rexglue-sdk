#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <queue>
#include <span>
#include <thread>
#include <vector>

#include <rex/math.h>
#include <rex/system/xobject.h>
#include <rex/types.h>

namespace rex::system {

struct XSOCKADDR {
  rex::be<uint16_t> address_family;
  char sa_data[14];
};

struct N_XSOCKADDR {
  N_XSOCKADDR() {}
  N_XSOCKADDR(const XSOCKADDR* other) { *this = *other; }
  N_XSOCKADDR& operator=(const XSOCKADDR& other) {
    address_family = other.address_family;
    std::memcpy(sa_data, other.sa_data, rex::countof(sa_data));
    return *this;
  }

  uint16_t address_family;
  char sa_data[14];
};

struct XSOCKADDR_IN {
  rex::be<uint16_t> sin_family;

  // Always big-endian!
  rex::be<uint16_t> sin_port;
  rex::be<uint32_t> sin_addr;
  // sin_zero is defined as __pad on Android, so prefixed here.
  char x_sin_zero[8];
};

// Xenia native sockaddr_in
struct N_XSOCKADDR_IN {
  N_XSOCKADDR_IN() {}
  N_XSOCKADDR_IN(const XSOCKADDR_IN* other) { *this = *other; }
  N_XSOCKADDR_IN& operator=(const XSOCKADDR_IN& other) {
    sin_family = other.sin_family;
    sin_port = other.sin_port;
    sin_addr = other.sin_addr;
    std::memset(x_sin_zero, 0, sizeof(x_sin_zero));

    return *this;
  }

  uint16_t sin_family;
  rex::be<uint16_t> sin_port;
  rex::be<uint32_t> sin_addr;
  // sin_zero is defined as __pad on Android, so prefixed here.
  char x_sin_zero[8];
};

class XSocket : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Socket;

  enum AddressFamily {
    X_AF_INET = 2,
  };

  enum Type {
    X_SOCK_STREAM = 1,
    X_SOCK_DGRAM = 2,
  };

  enum Protocol {
    X_IPPROTO_TCP = 6,
    X_IPPROTO_UDP = 17,

    // LIVE Voice and Data Protocol
    // https://blog.csdn.net/baozi3026/article/details/4277227
    // Format: [cbGameData][GameData(encrypted)][VoiceData(unencrypted)]
    X_IPPROTO_VDP = 254,
  };

  XSocket(KernelState* kernel_state);
  ~XSocket();

  uint64_t native_handle() const { return native_handle_; }
  uint16_t bound_port() const { return bound_port_; }

  // The host port a bind to guest_port takes: 1-1023 need privileges on a
  // POSIX host (and under Wine on one), so they move 10000 up; 0 (any free
  // port) and 1024 up stay. xenia-canary XSocket::Bind, upstream rexglue PR
  // #589.
  static constexpr uint16_t HostPortForBind(uint16_t guest_port) {
    return guest_port > 0 && guest_port < 1024 ? uint16_t(guest_port + 10000) : guest_port;
  }

  // The guest port of a host port seen as a sender's: the reverse of the above,
  // so that a title gets the port its peer bound, and an answer to it goes back.
  static constexpr uint16_t GuestPortFromHost(uint16_t host_port) {
    return host_port > 10000 && host_port < 11024 ? uint16_t(host_port - 10000) : host_port;
  }

  // The guest Winsock error of the socket call that just failed on this thread:
  // the host's, or the SDK's own for a call the host was not asked to make.
  static uint32_t LastHostError();

  X_STATUS Initialize(AddressFamily af, Type type, Protocol proto);
  X_STATUS Close();

  X_STATUS GetOption(uint32_t level, uint32_t optname, void* optval_ptr, uint32_t* optlen);
  X_STATUS SetOption(uint32_t level, uint32_t optname, void* optval_ptr, uint32_t optlen);
  X_STATUS IOControl(uint32_t cmd, uint8_t* arg_ptr);

  X_STATUS Connect(N_XSOCKADDR* name, int name_len);
  X_STATUS Bind(N_XSOCKADDR_IN* name, int name_len);
  X_STATUS Listen(int backlog);
  object_ref<XSocket> Accept(N_XSOCKADDR* name, int* name_len);
  X_STATUS GetSockName(N_XSOCKADDR* name, int* name_len);
  X_STATUS GetPeerName(N_XSOCKADDR* name, int* name_len);
  int Shutdown(int how);

  int Recv(uint8_t* buf, uint32_t buf_len, uint32_t flags);
  int Send(const uint8_t* buf, uint32_t buf_len, uint32_t flags);

  int RecvFrom(uint8_t* buf, uint32_t buf_len, uint32_t flags, N_XSOCKADDR_IN* from,
               uint32_t* from_len);
  int SendTo(uint8_t* buf, uint32_t buf_len, uint32_t flags, N_XSOCKADDR_IN* to, uint32_t to_len);

  // Returns a guest Winsock error, or zero when the operation was queued.
  // Completion is serialized with cancellation and close, and runs in the
  // global kernel region. The data span is valid for the duration of the call.
  using DatagramCompletion = std::function<void(uint32_t, std::span<const uint8_t>,
                                                const XSOCKADDR_IN&)>;
  uint32_t QueueDatagramReceive(uint32_t flags, const void* token, DatagramCompletion completion);
  void CancelDatagramReceives();
  bool IsDatagramReceivePending(const void* token);
  uint32_t ReceiveDatagram(uint32_t flags, std::vector<uint8_t>& data, XSOCKADDR_IN& source);

  struct packet {
    // These values are in network byte order.
    rex::be<uint16_t> src_port;
    rex::be<uint32_t> src_ip;

    uint16_t data_len;
    uint8_t data[1];
  };

  // Queue a packet into our internal buffer.
  bool QueuePacket(uint32_t src_ip, uint16_t src_port, const uint8_t* buf, size_t len);

 private:
  XSocket(KernelState* kernel_state, uint64_t native_handle);
  uint64_t native_handle_ = -1;

  // Settings of a new host socket, which make it answer as the console's does.
  void PrepareHostSocket();
  X_STATUS SetIpOption(uint32_t optname, const void* optval_ptr, uint32_t optlen);
  X_STATUS GetIpOption(uint32_t optname, void* optval_ptr, uint32_t* optlen);
  X_STATUS SetMulticastGroup(bool join, uint32_t group);
  // Passes a receive's or send's result on, with the error of a time limit that
  // ran out as Winsock's.
  int TimedResult(int result) const;

  AddressFamily af_;    // Address family
  Type type_;           // Type (DGRAM/Stream/etc)
  Protocol proto_;      // Protocol (TCP/UDP/etc)
  std::atomic<bool> option_5801_{false};
  std::atomic<bool> option_5802_{false};
  std::atomic<bool> exclusive_address_{false};
  std::atomic<bool> nonblocking_{false};
  std::atomic<uint8_t> ip_dscp_{0};
  // Under datagram_mutex_.
  std::vector<uint32_t> multicast_groups_;

  bool bound_ = false;  // Explicitly bound to an IP address?
  uint16_t bound_port_ = 0;
  // The host socket was seen with a local port (bound, or bound implicitly by
  // a send): UnboundDatagramReceive checks only until then.
  std::atomic<bool> bound_seen_{false};

  // A receive on a datagram socket that was never bound fails with WSAEINVAL
  // on the console and on Windows; a POSIX host (and Wine over one) binds it
  // on the fly and the receive waits for data that can't come. Sets the
  // host's error and returns true for such a socket. Upstream rexglue PR
  // #596.
  bool UnboundDatagramReceive();
  // Whether the host socket has a local port (bound_seen_).
  bool HasLocalPort();
  // net_lan off: gives a socket without a local port one on the loopback
  // address, before a send would bind it to every interface.
  void BindToLoopbackIfUnbound();

  struct PendingDatagram {
    uint64_t id;
    const void* token;
    uint32_t flags;
    DatagramCompletion completion;
  };
  void DatagramWorker(std::stop_token stop);
  void CancelDatagramReceivesLocked();
  uint32_t ReadDatagram(uint32_t flags, std::vector<uint8_t>& data, XSOCKADDR_IN& source,
                        bool poll);
  std::mutex receive_mutex_;
  std::mutex datagram_mutex_;
  std::condition_variable datagram_condition_;
  std::deque<PendingDatagram> pending_datagrams_;
  uint64_t next_datagram_id_ = 0;
  std::jthread datagram_worker_;
  bool receive_shutdown_ = false;

  bool broadcast_socket_ = false;

  std::unique_ptr<rex::thread::Event> event_;
  std::mutex incoming_packet_mutex_;
  std::queue<uint8_t*> incoming_packets_;
};

}  // namespace rex::system
