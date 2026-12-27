/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

// Disable warnings about unused parameters for kernel functions
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <algorithm>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#if REX_PLATFORM_MAC
#include <sys/select.h>
#endif

#include <fmt/format.h>

#include <rex/chrono/clock.h>
#include <rex/kernel/random_bytes.h>
#include <rex/kernel/xam/guest_fd_set.h>
#include <rex/kernel/xam/module.h>
#include <rex/kernel/xam/network_overlapped.h>
#include <rex/kernel/xam/private.h>
#include <rex/kernel/xboxkrnl/error.h>
#include <rex/kernel/xboxkrnl/threading.h>
#include <rex/logging.h>
#include <rex/net/wsa_startup.h>
#include <rex/net/xnaddr.h>
#include <rex/net/xnet_blocks.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/string.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xevent.h>
#include <rex/system/xsocket.h>
#include <rex/system/xthread.h>
#include <rex/system/xtypes.h>

#if REX_PLATFORM_WIN32
// NOTE: must be included last as it expects windows.h to already be included.
#define _WINSOCK_DEPRECATED_NO_WARNINGS  // inet_addr
#include <winsock2.h>                    // NOLINT(build/include_order)
#elif REX_PLATFORM_LINUX || REX_PLATFORM_MAC
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#endif

namespace rex {
namespace kernel {
namespace xam {
using namespace rex::system;
using namespace rex::system::xam;

// https://github.com/G91/TitanOffLine/blob/1e692d9bb9dfac386d08045ccdadf4ae3227bb5e/xkelib/xam/xamNet.h
enum {
  XNCALLER_INVALID = 0x0,
  XNCALLER_TITLE = 0x1,
  XNCALLER_SYSAPP = 0x2,
  XNCALLER_XBDM = 0x3,
  XNCALLER_TEST = 0x4,
  NUM_XNCALLER_TYPES = 0x4,
};

// https://github.com/pmrowla/hl2sdk-csgo/blob/master/common/xbox/xboxstubs.h
typedef struct {
  // FYI: IN_ADDR should be in network-byte order.
  in_addr ina;                    // IP address (zero if not static/DHCP)
  in_addr inaOnline;              // Online IP address (zero if not online)
  rex::be<uint16_t> wPortOnline;  // Online port
  uint8_t abEnet[6];              // Ethernet MAC address
  uint8_t abOnline[20];           // Online identification
} XNADDR;

typedef struct {
  rex::be<int32_t> status;
  rex::be<uint32_t> cina;
  in_addr aina[8];
} XNDNS;

typedef struct {
  uint8_t flags;
  uint8_t reserved;
  rex::be<uint16_t> probes_xmit;
  rex::be<uint16_t> probes_recv;
  rex::be<uint16_t> data_len;
  rex::be<uint32_t> data_ptr;
  rex::be<uint16_t> rtt_min_in_msecs;
  rex::be<uint16_t> rtt_med_in_msecs;
  rex::be<uint32_t> up_bits_per_sec;
  rex::be<uint32_t> down_bits_per_sec;
} XNQOSINFO;

typedef struct {
  rex::be<uint32_t> count;
  rex::be<uint32_t> count_pending;
  XNQOSINFO info[1];
} XNQOS;

struct Xsockaddr_t {
  rex::be<uint16_t> sa_family;
  char sa_data[14];
};

struct X_WSADATA {
  rex::be<uint16_t> version;
  rex::be<uint16_t> version_high;
  char description[256 + 1];
  char system_status[128 + 1];
  rex::be<uint16_t> max_sockets;
  rex::be<uint16_t> max_udpdg;
  rex::be<uint32_t> vendor_info_ptr;
};

struct XWSABUF {
  rex::be<uint32_t> len;
  rex::be<uint32_t> buf_ptr;
};

void LoadSockaddr(const uint8_t* ptr, sockaddr* out_addr) {
  out_addr->sa_family = memory::load_and_swap<uint16_t>(ptr + 0);
  switch (out_addr->sa_family) {
    case AF_INET: {
      auto in_addr = reinterpret_cast<sockaddr_in*>(out_addr);
      in_addr->sin_port = memory::load_and_swap<uint16_t>(ptr + 2);
      // Maybe? Depends on type.
      in_addr->sin_addr.s_addr = *(uint32_t*)(ptr + 4);
      break;
    }
    default:
      assert_unhandled_case(out_addr->sa_family);
      break;
  }
}

void StoreSockaddr(const sockaddr& addr, uint8_t* ptr) {
  switch (addr.sa_family) {
    case AF_UNSPEC:
      std::memset(ptr, 0, sizeof(addr));
      break;
    case AF_INET: {
      auto& in_addr = reinterpret_cast<const sockaddr_in&>(addr);
      memory::store_and_swap<uint16_t>(ptr + 0, in_addr.sin_family);
      memory::store_and_swap<uint16_t>(ptr + 2, in_addr.sin_port);
      // Maybe? Depends on type.
      memory::store_and_swap<uint32_t>(ptr + 4, in_addr.sin_addr.s_addr);
      break;
    }
    default:
      assert_unhandled_case(addr.sa_family);
      break;
  }
}

// https://github.com/joolswills/mameox/blob/master/MAMEoX/Sources/xbox_Network.cpp#L136
struct XNetStartupParams {
  uint8_t cfgSizeOfStruct;
  uint8_t cfgFlags;
  uint8_t cfgSockMaxDgramSockets;
  uint8_t cfgSockMaxStreamSockets;
  uint8_t cfgSockDefaultRecvBufsizeInK;
  uint8_t cfgSockDefaultSendBufsizeInK;
  uint8_t cfgKeyRegMax;
  uint8_t cfgSecRegMax;
  uint8_t cfgQosDataLimitDiv4;
  uint8_t cfgQosProbeTimeoutInSeconds;
  uint8_t cfgQosProbeRetries;
  uint8_t cfgQosSrvMaxSimultaneousResponses;
  uint8_t cfgQosPairWaitTimeInSeconds;
};

static_assert_size(XNetStartupParams, rex::net::kXNetStartupParamsSize);

u32 NetDll_XNetStartup_entry(u32 caller, ppc_ptr_t<XNetStartupParams> params) {
  auto xam = REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex");
  std::span<const uint8_t> given;
  if (params) {
    given = {reinterpret_cast<const uint8_t*>(params.host_address()), sizeof(XNetStartupParams)};
  }
  xam->StartXNet(false, given);

  /*
  if (!xam->xnet()) {
    auto xnet = new XNet(REX_KERNEL_STATE());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return 0;
}

u32 NetDll_XNetCleanup_entry(u32 caller, mapped_void params) {
  auto xam = REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex");
  xam->CleanupXNet(false);
  // auto xnet = xam->xnet();
  // xam->set_xnet(nullptr);

  // TODO: Shut down and delete.
  // delete xnet;

  return 0;
}

u32 NetDll_XNetGetOpt_entry(u32 one, u32 option_id, mapped_void buffer_ptr,
                            mapped_u32 buffer_size) {
  assert_true(one == 1);
  switch (option_id) {
    case 1: {
      if (*buffer_size < sizeof(XNetStartupParams)) {
        *buffer_size = sizeof(XNetStartupParams);
        return 0x2738;  // WSAEMSGSIZE
      }
      const auto params =
          REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex")->xnet_startup_params();
      std::memcpy(buffer_ptr, params.data(), params.size());
      *buffer_size = sizeof(XNetStartupParams);
      return 0;
    }
    default:
      REXKRNL_ERROR("NetDll_XNetGetOpt: option {} unimplemented", option_id);
      return 0x2726;  // WSAEINVAL
  }
}

u32 NetDll_XNetRandom_entry(u32 caller, mapped_void buffer_ptr, u32 length) {
  // Titles seed their own generators with it and pick servers and session keys.
  if (buffer_ptr) {
    FillRandomBytes({buffer_ptr.as<uint8_t*>(), length});
  }
  return 0;
}

u32 NetDll_WSAStartup_entry(u32 caller, u16 version, ppc_ptr_t<X_WSADATA> data_ptr) {
  REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex")->StartXNet(true, {});

// TODO(benvanik): abstraction layer needed.
#if REX_PLATFORM_WIN32
  WSADATA wsaData;
  ZeroMemory(&wsaData, sizeof(WSADATA));
  // Guest sockets run on host Winsock 2.2 whatever the title asks for: a
  // version the host refuses (0) made the title skip its network setup.
  int ret = WSAStartup(rex::net::kWsaHostVersion, &wsaData);
  if (ret) {
    return ret;
  }

  auto data_out = REX_KERNEL_MEMORY()->TranslateVirtual(data_ptr.guest_address());

  if (data_ptr) {
    const rex::net::WsaStartupVersions versions = rex::net::WsaStartupGuestVersions(version);
    data_ptr->version = versions.version;
    data_ptr->version_high = versions.version_high;
    std::memcpy(&data_ptr->description, wsaData.szDescription, 0x100);
    std::memcpy(&data_ptr->system_status, wsaData.szSystemStatus, 0x80);
    data_ptr->max_sockets = wsaData.iMaxSockets;
    data_ptr->max_udpdg = wsaData.iMaxUdpDg;

    // Some games (5841099F) want this value round-tripped - they'll compare if
    // it changes and bugcheck if it does.
    uint32_t vendor_ptr = memory::load_and_swap<uint32_t>(data_out + 0x190);
    memory::store_and_swap<uint32_t>(data_out + 0x190, vendor_ptr);
  }
#else
  int ret = 0;
  if (data_ptr) {
    // Guess these values!
    const rex::net::WsaStartupVersions versions = rex::net::WsaStartupGuestVersions(version);
    data_ptr->version = versions.version;
    data_ptr->version_high = versions.version_high;
    data_ptr->description[0] = '\0';
    data_ptr->system_status[0] = '\0';
    data_ptr->max_sockets = 100;
    data_ptr->max_udpdg = 1024;
  }
#endif

  // DEBUG
  /*
  auto xam = REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex");
  if (!xam->xnet()) {
    auto xnet = new XNet(REX_KERNEL_STATE());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return ret;
}

u32 NetDll_WSACleanup_entry(u32 caller) {
  // Host WSA keeps running, the runtime needs it.
  REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex")->CleanupXNet(true);
  return 0;
}

u32 NetDll_WSAGetLastError_entry() {
  return XThread::GetLastError();
}

namespace {

uint32_t ScatterDatagram(std::span<const uint8_t> data,
                         std::span<const std::span<uint8_t>> buffers) {
  const size_t total = data.size();
  for (auto buffer : buffers) {
    const size_t count = std::min(buffer.size(), data.size());
    if (count) {
      std::memcpy(buffer.data(), data.data(), count);
      data = data.subspan(count);
    }
  }
  return static_cast<uint32_t>(total - data.size());
}

}  // namespace

void CompleteDatagramReceive(uint32_t error, std::span<const uint8_t> data,
                            std::span<const std::span<uint8_t>> buffers,
                            const XSOCKADDR_IN& source, XSOCKADDR_IN* from_addr,
                            rex::be<uint32_t>* from_len, XWSAOVERLAPPED& overlapped, XEvent* event) {
  uint32_t bytes = 0, output_flags = 0;
  if (!error) {
    bytes = ScatterDatagram(data, buffers);
    if (from_addr) {
      *from_addr = source;
      *from_len = sizeof(source);
    }
    if (bytes < data.size()) {
      error = 10040;  // WSAEMSGSIZE
      output_flags = 0x8000;  // MSG_PARTIAL
    }
  }
  overlapped.internal_high = bytes;
  overlapped.offset.low = output_flags;
  std::atomic_thread_fence(std::memory_order_release);
  overlapped.internal = error ? X_HRESULT_FROM_WIN32(error) : 0;
  if (event) {
    event->Set(0, false);
  }
}

void CompleteDatagramSend(uint32_t bytes, XWSAOVERLAPPED& overlapped, XEvent* event) {
  overlapped.internal_high = bytes;
  overlapped.offset.low = 0;
  std::atomic_thread_fence(std::memory_order_release);
  overlapped.internal = 0;
  if (event) {
    event->Set(0, false);
  }
}

u32 NetDll_WSARecvFrom_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XWSABUF> buffers_ptr,
                             u32 buffer_count, mapped_u32 num_bytes_recv, mapped_u32 flags_ptr,
                             ppc_ptr_t<XSOCKADDR_IN> from_addr, mapped_u32 from_len,
                             ppc_ptr_t<XWSAOVERLAPPED> overlapped_ptr,
                             mapped_void completion_routine_ptr) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(10038);  // WSAENOTSOCK
    return -1;
  }
  if (!buffers_ptr || !buffer_count || buffer_count > 1024 ||
      (from_addr && (!from_len || from_len.value() < sizeof(XSOCKADDR_IN)))) {
    XThread::SetLastError(10022);  // WSAEINVAL
    return -1;
  }
  // Winsock completion routines have four arguments, unlike the kernel's
  // three-argument APC ABI. Event-based overlapped I/O is supported.
  if (completion_routine_ptr) {
    XThread::SetLastError(10045);  // WSAEOPNOTSUPP
    return -1;
  }
  std::vector<std::span<uint8_t>> buffers;
  buffers.reserve(buffer_count);
  for (uint32_t i = 0; i < buffer_count; ++i) {
    const uint32_t address = buffers_ptr[i].buf_ptr;
    const uint32_t length = buffers_ptr[i].len;
    if (length && (!address || uint64_t(address) + length > (uint64_t(1) << 32))) {
      XThread::SetLastError(10014);  // WSAEFAULT
      return -1;
    }
    buffers.emplace_back(REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(address), length);
  }
  const uint32_t flags = flags_ptr ? flags_ptr.value() : 0;
  if (overlapped_ptr) {
    auto global_lock = rex::thread::global_critical_region::AcquireDirect();
    object_ref<XEvent> event;
    if (overlapped_ptr->event_handle) {
      event = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped_ptr->event_handle);
      if (!event) {
        XThread::SetLastError(X_ERROR_INVALID_HANDLE);
        return -1;
      }
    }
    auto* overlapped = overlapped_ptr.host_address();
    auto completion = [buffers = std::move(buffers), from_addr, from_len, overlapped, event](
                          uint32_t error, std::span<const uint8_t> data, const XSOCKADDR_IN& source) {
      CompleteDatagramReceive(error, data, buffers, source, from_addr.host_address(),
                              from_len.host_address(), *overlapped, event.get());
    };
    const uint32_t error = socket->QueueDatagramReceive(flags, overlapped, std::move(completion));
    if (error) {
      XThread::SetLastError(error);
      return -1;
    }
    if (event) {
      event->Reset();
    }
    overlapped->internal = X_STATUS_PENDING;
    XThread::SetLastError(X_ERROR_IO_PENDING);
    return -1;
  }

  std::vector<uint8_t> data;
  XSOCKADDR_IN source{};
  const uint32_t error = socket->ReceiveDatagram(flags, data, source);
  if (error) {
    XThread::SetLastError(error);
    return -1;
  }
  const uint32_t bytes = ScatterDatagram(data, buffers);
  if (from_addr) {
    *from_addr = source;
    *from_len = sizeof(source);
  }
  if (num_bytes_recv) {
    *num_bytes_recv = bytes;
  }
  if (flags_ptr) {
    *flags_ptr = bytes < data.size() ? 0x8000u : 0u;
  }
  if (bytes < data.size()) {
    XThread::SetLastError(10040);  // WSAEMSGSIZE
    return -1;
  }
  return 0;
}

u32 NetDll_WSACancelOverlappedIO_entry(u32 caller, u32 socket_handle) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(10038);
    return -1;
  }
  socket->CancelDatagramReceives();
  return 0;
}

u32 NetDll_WSAGetOverlappedResult_entry(u32 caller, u32 socket_handle,
                                        ppc_ptr_t<XWSAOVERLAPPED> overlapped,
                                        mapped_u32 bytes, u32 wait, mapped_u32 flags) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket || !overlapped) {
    XThread::SetLastError(socket ? 10022 : 10038);
    return 0;
  }
  while (true) {
    object_ref<XEvent> event;
    {
      auto global_lock = rex::thread::global_critical_region::AcquireDirect();
      if (!socket->IsDatagramReceivePending(overlapped.host_address())) {
        const uint32_t status = overlapped->internal;
        if (status == X_STATUS_PENDING) {
          XThread::SetLastError(X_ERROR_IO_INCOMPLETE);
          return 0;
        }
        if (static_cast<int32_t>(status) < 0) {
          XThread::SetLastError(status & 0xFFFF);
          return 0;
        }
        if (bytes) *bytes = overlapped->internal_high;
        if (flags) *flags = overlapped->offset.low;
        return 1;
      }
      if (!wait || !overlapped->event_handle) {
        XThread::SetLastError(X_ERROR_IO_INCOMPLETE);
        return 0;
      }
      event = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped->event_handle);
    }
    if (!event) {
      XThread::SetLastError(X_ERROR_INVALID_HANDLE);
      return 0;
    }
    // A caller may use an auto-reset event shared with a second waiter. Poll
    // the operation again even if that waiter consumed the completion signal.
    uint64_t timeout = static_cast<uint64_t>(-100000LL);  // 10 ms, in 100 ns ticks.
    event->Wait(0, 0, false, &timeout);
  }
}

// If the socket is a VDP socket, buffer 0 is the game data length, and buffer 1
// is the unencrypted game data.
u32 NetDll_WSASendTo_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XWSABUF> buffers,
                           u32 num_buffers, mapped_u32 num_bytes_sent, u32 flags,
                           ppc_ptr_t<XSOCKADDR_IN> to_ptr, u32 to_len,
                           ppc_ptr_t<XWSAOVERLAPPED> overlapped, mapped_void completion_routine) {
  assert(!completion_routine);

  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // Our sockets implementation doesn't support multiple buffers, so we need
  // to combine the buffers the game has given us!
  std::vector<uint8_t> combined_buffer_mem;
  uint32_t combined_buffer_size = 0;
  uint32_t combined_buffer_offset = 0;
  for (uint32_t i = 0; i < num_buffers; i++) {
    combined_buffer_size += buffers[i].len;
    combined_buffer_mem.resize(combined_buffer_size);
    uint8_t* combined_buffer = combined_buffer_mem.data();

    std::memcpy(combined_buffer + combined_buffer_offset,
                REX_KERNEL_MEMORY()->TranslateVirtual(buffers[i].buf_ptr), buffers[i].len);
    combined_buffer_offset += buffers[i].len;
  }

  N_XSOCKADDR_IN native_to;
  if (to_ptr) {
    native_to = *to_ptr;
  }
  const int sent = socket->SendTo(combined_buffer_mem.data(), combined_buffer_size, flags,
                                  to_ptr ? &native_to : nullptr, to_len);
  if (sent < 0) {
    // The byte count, the request and its event are left alone.
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }
  if (num_bytes_sent) {
    *num_bytes_sent = static_cast<uint32_t>(sent);
  }
  if (overlapped) {
    auto global_lock = rex::thread::global_critical_region::AcquireDirect();
    object_ref<XEvent> event;
    if (overlapped->event_handle) {
      event = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped->event_handle);
    }
    CompleteDatagramSend(static_cast<uint32_t>(sent), *overlapped.host_address(), event.get());
  }
  return 0;
}

u32 NetDll_WSAWaitForMultipleEvents_entry(u32 num_events, mapped_u32 events, u32 wait_all,
                                          u32 timeout, u32 alertable) {
  if (!num_events || num_events > 64) {
    XThread::SetLastError(87);  // ERROR_INVALID_PARAMETER
    return ~0u;
  }

  uint64_t timeout_wait = WsaTimeoutToTicks(timeout);

  X_STATUS result = 0;
  do {
    // The kernel wait type is 0 for WaitAll and 1 for WaitAny.
    result = xboxkrnl::xeNtWaitForMultipleObjectsEx(num_events, events, wait_all ? 0 : 1, 1,
                                                    alertable,
                                                    timeout != -1 ? &timeout_wait : nullptr);
  } while (result == X_STATUS_ALERTED);

  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return ~0u;
  }
  // The signaled event's index, WSA_WAIT_TIMEOUT or WSA_WAIT_IO_COMPLETION.
  return result;
}

u32 NetDll_WSACreateEvent_entry() {
  auto ev = object_ref<XEvent>(new XEvent(REX_KERNEL_STATE()));
  ev->Initialize(true, false);
  return ev->handle();
}

u32 NetDll_WSACloseEvent_entry(u32 event_handle) {
  X_STATUS result = REX_KERNEL_OBJECTS()->ReleaseHandle(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}

u32 NetDll_WSAResetEvent_entry(u32 event_handle) {
  X_STATUS result = xboxkrnl::xeNtClearEvent(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}

u32 NetDll_WSASetEvent_entry(u32 event_handle) {
  X_STATUS result = xboxkrnl::xeNtSetEvent(event_handle, nullptr);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}

struct XnAddrStatus {
  // Address acquisition is not yet complete
  static const uint32_t XNET_GET_XNADDR_PENDING = 0x00000000;
  // XNet is uninitialized or no debugger found
  static const uint32_t XNET_GET_XNADDR_NONE = 0x00000001;
  // Host has ethernet address (no IP address)
  static const uint32_t XNET_GET_XNADDR_ETHERNET = 0x00000002;
  // Host has statically assigned IP address
  static const uint32_t XNET_GET_XNADDR_STATIC = 0x00000004;
  // Host has DHCP assigned IP address
  static const uint32_t XNET_GET_XNADDR_DHCP = 0x00000008;
  // Host has PPPoE assigned IP address
  static const uint32_t XNET_GET_XNADDR_PPPOE = 0x00000010;
  // Host has one or more gateways configured
  static const uint32_t XNET_GET_XNADDR_GATEWAY = 0x00000020;
  // Host has one or more DNS servers configured
  static const uint32_t XNET_GET_XNADDR_DNS = 0x00000040;
  // Host is currently connected to online service
  static const uint32_t XNET_GET_XNADDR_ONLINE = 0x00000080;
  // Network configuration requires troubleshooting
  static const uint32_t XNET_GET_XNADDR_TROUBLESHOOT = 0x00008000;
};

u32 NetDll_XNetGetTitleXnAddr_entry(u32 caller, ppc_ptr_t<XNADDR> addr_ptr) {
  // Just return a loopback address atm.
  addr_ptr->ina.s_addr = htonl(INADDR_LOOPBACK);
  addr_ptr->inaOnline.s_addr = 0;
  addr_ptr->wPortOnline = 0;

  // TODO(gibbed): A proper mac address.
  // RakNet's 360 version appears to depend on abEnet to create "random" 64-bit
  // numbers. A zero value will cause RakPeer::Startup to fail. This causes
  // 58411436 to crash on startup.
  // The 360-specific code is scrubbed from the RakNet repo, but there's still
  // traces of what it's doing which match the game code.
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L382
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4527
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4467
  // "Mac address is a poor solution because you can't have multiple connections
  // from the same system"
  std::memset(addr_ptr->abEnet, 0xCC, 6);

  std::memset(addr_ptr->abOnline, 0, 20);

  return XnAddrStatus::XNET_GET_XNADDR_STATIC;
}

u32 NetDll_XNetGetDebugXnAddr_entry(u32 caller, ppc_ptr_t<XNADDR> addr_ptr) {
  addr_ptr.Zero();

  // XNET_GET_XNADDR_NONE causes caller to gracefully return.
  return XnAddrStatus::XNET_GET_XNADDR_NONE;
}

u32 NetDll_XNetXnAddrToMachineId_entry(u32 caller, ppc_ptr_t<XNADDR> addr_ptr, mapped_u32 id_ptr) {
  // Tell the caller we're not signed in to live (non-zero ret)
  return 1;
}

u32 NetDll_XNetInAddrToString_entry(u32 caller, u32 in_addr, mapped_string string_out,
                                    u32 string_size) {
  const std::string text = fmt::format("{}.{}.{}.{}", in_addr >> 24, (in_addr >> 16) & 0xFF,
                                       (in_addr >> 8) & 0xFF, in_addr & 0xFF);
  if (string_out && string_size) {
    const size_t count = std::min<size_t>(text.size(), string_size - 1);
    std::memcpy(string_out.host_address(), text.data(), count);
    string_out[count] = '\0';
  }
  return 0;
}

// This converts a XNet address to an IN_ADDR. The IN_ADDR is used for
// subsequent socket calls (like a handle to a XNet address)
// The online address, else the LAN one (upstream rexglue ab7ed503, PR #570):
// System Link titles connect to what this writes.
u32 NetDll_XNetXnAddrToInAddr_entry(u32 caller, ppc_ptr_t<XNADDR> xn_addr, mapped_void xid,
                                    mapped_void in_addr) {
  if (!xn_addr || !in_addr) {
    return 1;
  }
  // Raw IN_ADDR words: both sides stay in network byte order.
  uint32_t ina = 0;
  uint32_t ina_online = 0;
  std::memcpy(&ina, &xn_addr->ina, sizeof(ina));
  std::memcpy(&ina_online, &xn_addr->inaOnline, sizeof(ina_online));
  const uint32_t addr = rex::net::XnAddrInAddr(ina, ina_online);
  std::memcpy(in_addr.host_address(), &addr, sizeof(addr));
  return addr ? 0 : 1;
}

// Does the reverse of the above.
// FIXME: Arguments may not be correct.
u32 NetDll_XNetInAddrToXnAddr_entry(u32 caller, mapped_void in_addr, ppc_ptr_t<XNADDR> xn_addr,
                                    mapped_void xid) {
  return 1;
}

// https://www.google.com/patents/WO2008112448A1?cl=en
// Reserves a port for use by system link
u32 NetDll_XNetSetSystemLinkPort_entry(u32 caller, u32 port) {
  return 1;
}

// Flags for system link broadcasts seen from other versions of the title:
// XNET_BROADCAST_VERSION_OLDER (1), XNET_BROADCAST_VERSION_NEWER (2). There is
// no system link here, so none were seen. The stub left r3 (the caller, 1 for a
// title) as the result: "an older version is on the network".
u32 NetDll_XNetGetBroadcastVersionStatus_entry(u32 caller, u32 reset) {
  return 0;
}

// https://github.com/ILOVEPIE/Cxbx-Reloaded/blob/master/src/CxbxKrnl/EmuXOnline.h#L39
struct XEthernetStatus {
  static const uint32_t XNET_ETHERNET_LINK_ACTIVE = 0x01;
  static const uint32_t XNET_ETHERNET_LINK_100MBPS = 0x02;
  static const uint32_t XNET_ETHERNET_LINK_10MBPS = 0x04;
  static const uint32_t XNET_ETHERNET_LINK_FULL_DUPLEX = 0x08;
  static const uint32_t XNET_ETHERNET_LINK_HALF_DUPLEX = 0x10;
};

u32 NetDll_XNetGetEthernetLinkStatus_entry(u32 caller) {
  return 0;
}

// The lookup results the title has to release.
static rex::net::XNetBlocks& GuestXNetBlocks() {
  static rex::net::XNetBlocks blocks;
  return blocks;
}

u32 NetDll_XNetDnsLookup_entry(u32 caller, mapped_string host, u32 event_handle, mapped_u32 pdns) {
  // TODO(gibbed): actually implement this
  if (pdns) {
    auto dns_guest = REX_KERNEL_MEMORY()->SystemHeapAlloc(sizeof(XNDNS));
    auto dns = REX_KERNEL_MEMORY()->TranslateVirtual<XNDNS*>(dns_guest);
    dns->status = 1;  // non-zero = error
    GuestXNetBlocks().Add(rex::net::XNetBlocks::Kind::kDns, dns_guest);
    *pdns = dns_guest;
  }
  if (event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}

u32 NetDll_XNetDnsRelease_entry(u32 caller, ppc_ptr_t<XNDNS> dns) {
  if (!dns) {
    return X_STATUS_INVALID_PARAMETER;
  }
  if (GuestXNetBlocks().Remove(rex::net::XNetBlocks::Kind::kDns, dns.guest_address())) {
    REX_KERNEL_MEMORY()->SystemHeapFree(dns.guest_address());
  }
  return 0;
}

u32 NetDll_XNetQosServiceLookup_entry(u32 caller, u32 flags, u32 event_handle, mapped_u32 pqos) {
  // Set pqos as some games will try accessing it despite non-successful result
  if (pqos) {
    auto qos_guest = REX_KERNEL_MEMORY()->SystemHeapAlloc(sizeof(XNQOS));
    auto qos = REX_KERNEL_MEMORY()->TranslateVirtual<XNQOS*>(qos_guest);
    qos->count = qos->count_pending = 0;
    GuestXNetBlocks().Add(rex::net::XNetBlocks::Kind::kQos, qos_guest);
    *pqos = qos_guest;
  }
  if (event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}

u32 NetDll_XNetQosRelease_entry(u32 caller, ppc_ptr_t<XNQOS> qos) {
  if (!qos) {
    return X_STATUS_INVALID_PARAMETER;
  }
  if (GuestXNetBlocks().Remove(rex::net::XNetBlocks::Kind::kQos, qos.guest_address())) {
    REX_KERNEL_MEMORY()->SystemHeapFree(qos.guest_address());
  }
  return 0;
}

u32 NetDll_XNetQosListen_entry(u32 caller, mapped_void id, mapped_void data, u32 data_size, u32 r7,
                               u32 flags) {
  return X_ERROR_FUNCTION_FAILED;
}

u32 NetDll_inet_addr_entry(mapped_string addr_ptr) {
  if (!addr_ptr) {
    return -1;
  }

  uint32_t addr = inet_addr(addr_ptr);
  // https://docs.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-inet_addr#return-value
  // Based on console research it seems like x360 uses old version of inet_addr
  // In case of empty string it return 0 instead of -1
  if (addr == -1 && !addr_ptr.value().length()) {
    return 0;
  }

  return rex::byte_swap(addr);
}

u32 NetDll_socket_entry(u32 caller, u32 af, u32 type, u32 protocol) {
  auto socket = object_ref<XSocket>(new XSocket(REX_KERNEL_STATE()));
  X_STATUS result =
      socket->Initialize(XSocket::AddressFamily((uint32_t)af), XSocket::Type((uint32_t)type),
                         XSocket::Protocol((uint32_t)protocol));

  if (XFAILED(result)) {
    const uint32_t error = XSocket::LastHostError();
    socket->ReleaseHandle();
    XThread::SetLastError(error);
    return -1;
  }

  return socket->handle();
}

u32 NetDll_closesocket_entry(u32 caller, u32 socket_handle) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // TODO: Absolutely delete this object. It is no longer valid after calling
  // closesocket.
  socket->Close();
  socket->ReleaseHandle();
  return 0;
}

i32 NetDll_shutdown_entry(u32 caller, u32 socket_handle, i32 how) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  auto ret = socket->Shutdown(how);
  if (ret == -1) {
    XThread::SetLastError(XSocket::LastHostError());
  }
  return ret;
}

u32 NetDll_setsockopt_entry(u32 caller, u32 socket_handle, u32 level, u32 optname,
                            mapped_void optval_ptr, u32 optlen) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->SetOption(level, optname, optval_ptr, optlen);
  if (XFAILED(status)) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }
  return 0;
}

u32 NetDll_ioctlsocket_entry(u32 caller, u32 socket_handle, u32 cmd, mapped_void arg_ptr) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->IOControl(cmd, arg_ptr);
  if (XFAILED(status)) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }

  // TODO
  return 0;
}

u32 NetDll_bind_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR_IN> name, u32 namelen) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  if (!name) {
    XThread::SetLastError(0x271E);  // WSAEFAULT
    return -1;
  }
  N_XSOCKADDR_IN native_name(name);
  X_STATUS status = socket->Bind(&native_name, namelen);
  if (XFAILED(status)) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }

  return 0;
}

u32 NetDll_connect_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR> name, u32 namelen) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  if (!name) {
    XThread::SetLastError(0x271E);  // WSAEFAULT
    return -1;
  }
  N_XSOCKADDR native_name(name);
  X_STATUS status = socket->Connect(&native_name, namelen);
  if (XFAILED(status)) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }

  return 0;
}

u32 NetDll_listen_entry(u32 caller, u32 socket_handle, i32 backlog) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->Listen(backlog);
  if (XFAILED(status)) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }

  return 0;
}

u32 NetDll_accept_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR> addr_ptr,
                        mapped_u32 addrlen_ptr) {
  // The address is optional but one asked for needs room.
  if (addr_ptr && (!addrlen_ptr || *addrlen_ptr < sizeof(XSOCKADDR))) {
    // WSAEFAULT
    XThread::SetLastError(0x271E);
    return -1;
  }

  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // Only the 16-byte address is filled, whatever length the guest passes.
  N_XSOCKADDR native_addr;
  int native_len = static_cast<int>(sizeof(native_addr));
  auto new_socket = socket->Accept(addr_ptr ? &native_addr : nullptr, &native_len);
  if (new_socket) {
    if (addr_ptr) {
      addr_ptr->address_family = native_addr.address_family;
      std::memcpy(addr_ptr->sa_data, native_addr.sa_data, sizeof(native_addr.sa_data));
      *addrlen_ptr = native_len;
    }
    return new_socket->handle();
  } else {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }
}

// Whether a host socket can go in a host fd_set. A POSIX one is a bitmap of
// FD_SETSIZE descriptors; a Win32 one is a list that takes any socket handle.
// A closed socket's is -1.
inline bool FitsHostFdSet(uint64_t handle) {
#if REX_PLATFORM_WIN32
  return handle != uint64_t(-1);
#else
  return handle < static_cast<uint64_t>(FD_SETSIZE);
#endif
}

struct host_set {
  struct Entry {
    // The title's own handle: a socket can have several.
    uint32_t handle;
    object_ref<XSocket> socket;
  };
  std::vector<Entry> entries;

  // False if the set holds a handle that isn't a socket's.
  bool Load(const x_fd_set* guest_set) {
    const auto handles = guest_set->handles();
    entries.reserve(handles.size());
    for (uint32_t handle : handles) {
      auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(handle);
      if (!socket) {
        return false;
      }
      entries.push_back({handle, std::move(socket)});
    }
    return true;
  }

  void Store(x_fd_set* guest_set) const {
    std::vector<uint32_t> ready;
    ready.reserve(entries.size());
    for (const Entry& entry : entries) {
      ready.push_back(entry.handle);
    }
    guest_set->StoreReady(ready);
  }

  // Raises max_handle to the highest host handle it sets.
  void Store(fd_set* native_set, int& max_handle) const {
    FD_ZERO(native_set);
    for (const Entry& entry : entries) {
      const uint64_t handle = entry.socket->native_handle();
      if (!FitsHostFdSet(handle)) {
        REXKRNL_ERROR("NetDll_select: host socket {} can't be waited on", int64_t(handle));
        continue;
      }
      FD_SET(handle, native_set);
#if REX_PLATFORM_WIN32
      if (!FD_ISSET(handle, native_set)) {
        REXKRNL_ERROR("NetDll_select: more than {} host sockets in a set", FD_SETSIZE);
      }
#endif
      max_handle = std::max(max_handle, static_cast<int>(handle));
    }
  }

  // Keeps the ready sockets.
  void UpdateFrom(fd_set* native_set) {
    std::erase_if(entries, [&](const Entry& entry) {
      const uint64_t handle = entry.socket->native_handle();
      return !FitsHostFdSet(handle) || !FD_ISSET(handle, native_set);
    });
  }
};

i32 NetDll_select_entry(i32 caller, i32 nfds, ppc_ptr_t<x_fd_set> readfds,
                        ppc_ptr_t<x_fd_set> writefds, ppc_ptr_t<x_fd_set> exceptfds,
                        mapped_void timeout_ptr) {
  // The guest's nfds means nothing to Winsock and a title can pass anything;
  // a POSIX host looks only at the descriptors below the one it is given, so it
  // gets the highest host handle plus one (xenia-edge 1d728cd9d).
  int max_handle = -1;
  host_set host_readfds;
  host_set host_writefds;
  host_set host_exceptfds;
  // Both fail with the sets as they were (xenia-edge 4f4f36806).
  if ((readfds && !host_readfds.Load(readfds)) || (writefds && !host_writefds.Load(writefds)) ||
      (exceptfds && !host_exceptfds.Load(exceptfds))) {
    XThread::SetLastError(0x2736);  // WSAENOTSOCK
    return -1;
  }
  if (host_readfds.entries.empty() && host_writefds.entries.empty() &&
      host_exceptfds.entries.empty()) {
    XThread::SetLastError(0x2726);  // WSAEINVAL
    return -1;
  }
  fd_set native_readfds = {};
  fd_set native_writefds = {};
  fd_set native_exceptfds = {};
  host_readfds.Store(&native_readfds, max_handle);
  host_writefds.Store(&native_writefds, max_handle);
  host_exceptfds.Store(&native_exceptfds, max_handle);
  const int native_nfds = max_handle + 1;
  timeval* timeout_in = nullptr;
  timeval timeout;
  if (timeout_ptr) {
    timeout = {static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[0]),
               static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[1])};
    chrono::Clock::ScaleGuestDurationTimeval(reinterpret_cast<int32_t*>(&timeout.tv_sec),
                                             reinterpret_cast<int32_t*>(&timeout.tv_usec));
    timeout_in = &timeout;
  }
  int ret = select(native_nfds, readfds ? &native_readfds : nullptr,
                   writefds ? &native_writefds : nullptr,
                   exceptfds ? &native_exceptfds : nullptr, timeout_in);
  if (ret < 0) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }
  if (readfds) {
    host_readfds.UpdateFrom(&native_readfds);
    host_readfds.Store(readfds);
  }
  if (writefds) {
    host_writefds.UpdateFrom(&native_writefds);
    host_writefds.Store(writefds);
  }
  if (exceptfds) {
    host_exceptfds.UpdateFrom(&native_exceptfds);
    host_exceptfds.Store(exceptfds);
  }

  // The console counts every ready entry, also a socket's second one.
  return static_cast<i32>(host_readfds.entries.size() + host_writefds.entries.size() +
                          host_exceptfds.entries.size());
}

u32 NetDll_recv_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len, u32 flags) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  const int received = socket->Recv(buf_ptr, buf_len, flags);
  if (received < 0) {
    XThread::SetLastError(XSocket::LastHostError());
  }
  return received;
}

u32 NetDll_recvfrom_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len,
                          u32 flags, ppc_ptr_t<XSOCKADDR_IN> from_ptr, mapped_u32 fromlen_ptr) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_from;
  if (from_ptr) {
    native_from = *from_ptr;
  }
  uint32_t native_fromlen = fromlen_ptr ? fromlen_ptr.value() : 0;
  int ret =
      socket->RecvFrom(buf_ptr, buf_len, flags, &native_from, fromlen_ptr ? &native_fromlen : 0);
  if (ret == -1) {
    XThread::SetLastError(XSocket::LastHostError());
  }

  if (from_ptr) {
    from_ptr->sin_family = native_from.sin_family;
    from_ptr->sin_port = native_from.sin_port;
    from_ptr->sin_addr = native_from.sin_addr;
    std::memset(from_ptr->x_sin_zero, 0, sizeof(from_ptr->x_sin_zero));
  }
  if (fromlen_ptr) {
    *fromlen_ptr = native_fromlen;
  }


  return ret;
}

u32 NetDll_send_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len, u32 flags) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  const int sent = socket->Send(buf_ptr, buf_len, flags);
  if (sent < 0) {
    XThread::SetLastError(XSocket::LastHostError());
  }
  return sent;
}

u32 NetDll_sendto_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len, u32 flags,
                        ppc_ptr_t<XSOCKADDR_IN> to_ptr, u32 to_len) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_to;
  if (to_ptr) {
    native_to = *to_ptr;
  }
  const int sent =
      socket->SendTo(buf_ptr, buf_len, flags, to_ptr ? &native_to : nullptr, to_len);
  if (sent < 0) {
    XThread::SetLastError(XSocket::LastHostError());
  }
  return sent;
}

u32 NetDll___WSAFDIsSet_entry(u32 socket_handle, ppc_ptr_t<x_fd_set> fd_set) {
  return fd_set && fd_set->Contains(socket_handle) ? 1 : 0;
}

void NetDll_WSASetLastError_entry(u32 error_code) {
  XThread::SetLastError(error_code);
}

//=============================================================================
// Ported from xenia-canary (xam_net.cc) for the ReXGlue fork
//=============================================================================

u32 NetDll_WSAStartupEx_entry(u32 caller, u16 version, ppc_ptr_t<X_WSADATA> data_ptr,
                              u32 version_requested) {
  return NetDll_WSAStartup_entry(caller, version, data_ptr);
}

u32 NetDll_XNetStartupEx_entry(u32 caller, ppc_ptr_t<XNetStartupParams> params,
                               u32 version_requested) {
  return NetDll_XNetStartup_entry(caller, params);
}

// getsockname and getpeername.
static u32 GetSocketName(u32 socket_handle, ppc_ptr_t<XSOCKADDR> addr_ptr, mapped_u32 addrlen_ptr,
                         X_STATUS (XSocket::*get_name)(N_XSOCKADDR*, int*)) {
  if (!addr_ptr || !addrlen_ptr) {
    // WSAEFAULT
    XThread::SetLastError(0x271E);
    return -1;
  }

  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // As in NetDll_accept: the host address comes back with the family in host
  // byte order and goes to the guest big-endian.
  N_XSOCKADDR native_addr;
  int native_len = static_cast<int>(sizeof(native_addr));
  if (XFAILED((socket.get()->*get_name)(&native_addr, &native_len))) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }
  const uint32_t guest_len = *addrlen_ptr;
  if (guest_len >= sizeof(addr_ptr->address_family)) {
    addr_ptr->address_family = native_addr.address_family;
    std::memcpy(addr_ptr->sa_data, native_addr.sa_data,
                std::min<size_t>(guest_len - sizeof(addr_ptr->address_family),
                                 sizeof(native_addr.sa_data)));
  }
  *addrlen_ptr = native_len;
  return 0;
}

u32 NetDll_getsockname_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR> addr_ptr,
                             mapped_u32 addrlen_ptr) {
  return GetSocketName(socket_handle, addr_ptr, addrlen_ptr, &XSocket::GetSockName);
}

u32 NetDll_getpeername_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR> addr_ptr,
                             mapped_u32 addrlen_ptr) {
  return GetSocketName(socket_handle, addr_ptr, addrlen_ptr, &XSocket::GetPeerName);
}

u32 NetDll_getsockopt_entry(u32 caller, u32 socket_handle, u32 level, u32 optname,
                            mapped_void optval_ptr, mapped_u32 optlen_ptr) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }
  if (!optval_ptr || !optlen_ptr) {
    // WSAEFAULT
    XThread::SetLastError(0x271E);
    return -1;
  }

  uint32_t native_len = *optlen_ptr;
  if (XFAILED(socket->GetOption(level, optname, optval_ptr, &native_len))) {
    XThread::SetLastError(XSocket::LastHostError());
    return -1;
  }
  *optlen_ptr = native_len;
  return 0;
}

u32 NetDll_XHttpStartup_entry(u32 caller, u32 reserved, u32 reserved_ptr) {
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}

u32 NetDll_XHttpOpen_entry(u32 caller, mapped_string user_agent, u32 access_type,
                           mapped_string proxy_name, mapped_string proxy_bypass, u32 flags) {
  // No XHTTP: a null session handle.
  XThread::SetLastError(X_RESULT_FROM_WIN32(0x00000032L) /* ERROR_NOT_SUPPORTED */);
  return 0;
}

u32 NetDll_XNetCreateKey_entry(u32 caller, mapped_void key_id, mapped_void exchange_key) {
  if (key_id) {
    std::memset(key_id, 0xBE, 8);
  }
  if (exchange_key) {
    std::memset(exchange_key, 0xBE, 16);
  }
  return 0;
}

u32 NetDll_XNetRegisterKey_entry(u32 caller, mapped_void key_id, mapped_void exchange_key) {
  return 0;
}

u32 NetDll_XNetUnregisterKey_entry(u32 caller, mapped_void key_id) {
  return 0;
}

u32 XNetLogonGetMachineID_entry(mapped_u64 machine_id_ptr) {
  if (machine_id_ptr) {
    *machine_id_ptr = 0;
  }
  return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
}

u32 XampXAuthStartup_entry(mapped_u32 settings) {
  // XAUTH_SETTINGS starts with its size, which must be 8.
  if (!settings || *settings != 8) {
    return 0x80158401;
  }
  return 0x80158406;
}

void XampXAuthShutdown_entry(mapped_u32 xauth_count_ptr) {
  if (xauth_count_ptr) {
    *xauth_count_ptr = 0;
  }
}

u32 XampXAuthGetTitleBuffer_entry() {
  // Non-zero crashes titles: there is no buffer from XampXAuthStartup.
  return 0;
}

}  // namespace xam
}  // namespace kernel
}  // namespace rex

REX_EXPORT(__imp__NetDll_XNetStartup, rex::kernel::xam::NetDll_XNetStartup_entry)
REX_EXPORT(__imp__NetDll_XNetCleanup, rex::kernel::xam::NetDll_XNetCleanup_entry)
REX_EXPORT(__imp__NetDll_XNetGetOpt, rex::kernel::xam::NetDll_XNetGetOpt_entry)
REX_EXPORT(__imp__NetDll_XNetRandom, rex::kernel::xam::NetDll_XNetRandom_entry)
REX_EXPORT(__imp__NetDll_WSAStartup, rex::kernel::xam::NetDll_WSAStartup_entry)
REX_EXPORT(__imp__NetDll_WSACleanup, rex::kernel::xam::NetDll_WSACleanup_entry)
REX_EXPORT(__imp__NetDll_WSAGetLastError, rex::kernel::xam::NetDll_WSAGetLastError_entry)
REX_EXPORT(__imp__NetDll_WSARecvFrom, rex::kernel::xam::NetDll_WSARecvFrom_entry)
REX_EXPORT(__imp__NetDll_WSASendTo, rex::kernel::xam::NetDll_WSASendTo_entry)
REX_EXPORT(__imp__NetDll_WSAWaitForMultipleEvents,
           rex::kernel::xam::NetDll_WSAWaitForMultipleEvents_entry)
REX_EXPORT(__imp__NetDll_WSACreateEvent, rex::kernel::xam::NetDll_WSACreateEvent_entry)
REX_EXPORT(__imp__NetDll_WSACloseEvent, rex::kernel::xam::NetDll_WSACloseEvent_entry)
REX_EXPORT(__imp__NetDll_WSAResetEvent, rex::kernel::xam::NetDll_WSAResetEvent_entry)
REX_EXPORT(__imp__NetDll_WSASetEvent, rex::kernel::xam::NetDll_WSASetEvent_entry)
REX_EXPORT(__imp__NetDll_XNetGetTitleXnAddr, rex::kernel::xam::NetDll_XNetGetTitleXnAddr_entry)
REX_EXPORT(__imp__NetDll_XNetGetDebugXnAddr, rex::kernel::xam::NetDll_XNetGetDebugXnAddr_entry)
REX_EXPORT(__imp__NetDll_XNetXnAddrToMachineId,
           rex::kernel::xam::NetDll_XNetXnAddrToMachineId_entry)
REX_EXPORT(__imp__NetDll_XNetInAddrToString, rex::kernel::xam::NetDll_XNetInAddrToString_entry)
REX_EXPORT(__imp__NetDll_XNetXnAddrToInAddr, rex::kernel::xam::NetDll_XNetXnAddrToInAddr_entry)
REX_EXPORT(__imp__NetDll_XNetInAddrToXnAddr, rex::kernel::xam::NetDll_XNetInAddrToXnAddr_entry)
REX_EXPORT(__imp__NetDll_XNetSetSystemLinkPort,
           rex::kernel::xam::NetDll_XNetSetSystemLinkPort_entry)
REX_EXPORT(__imp__NetDll_XNetGetBroadcastVersionStatus,
           rex::kernel::xam::NetDll_XNetGetBroadcastVersionStatus_entry)
REX_EXPORT(__imp__NetDll_XNetGetEthernetLinkStatus,
           rex::kernel::xam::NetDll_XNetGetEthernetLinkStatus_entry)
REX_EXPORT(__imp__NetDll_XNetDnsLookup, rex::kernel::xam::NetDll_XNetDnsLookup_entry)
REX_EXPORT(__imp__NetDll_XNetDnsRelease, rex::kernel::xam::NetDll_XNetDnsRelease_entry)
REX_EXPORT(__imp__NetDll_XNetQosServiceLookup, rex::kernel::xam::NetDll_XNetQosServiceLookup_entry)
REX_EXPORT(__imp__NetDll_XNetQosRelease, rex::kernel::xam::NetDll_XNetQosRelease_entry)
REX_EXPORT(__imp__NetDll_XNetQosListen, rex::kernel::xam::NetDll_XNetQosListen_entry)
REX_EXPORT(__imp__NetDll_inet_addr, rex::kernel::xam::NetDll_inet_addr_entry)
REX_EXPORT(__imp__NetDll_socket, rex::kernel::xam::NetDll_socket_entry)
REX_EXPORT(__imp__NetDll_closesocket, rex::kernel::xam::NetDll_closesocket_entry)
REX_EXPORT(__imp__NetDll_shutdown, rex::kernel::xam::NetDll_shutdown_entry)
REX_EXPORT(__imp__NetDll_setsockopt, rex::kernel::xam::NetDll_setsockopt_entry)
REX_EXPORT(__imp__NetDll_ioctlsocket, rex::kernel::xam::NetDll_ioctlsocket_entry)
REX_EXPORT(__imp__NetDll_bind, rex::kernel::xam::NetDll_bind_entry)
REX_EXPORT(__imp__NetDll_connect, rex::kernel::xam::NetDll_connect_entry)
REX_EXPORT(__imp__NetDll_listen, rex::kernel::xam::NetDll_listen_entry)
REX_EXPORT(__imp__NetDll_accept, rex::kernel::xam::NetDll_accept_entry)
REX_EXPORT(__imp__NetDll_select, rex::kernel::xam::NetDll_select_entry)
REX_EXPORT(__imp__NetDll_recv, rex::kernel::xam::NetDll_recv_entry)
REX_EXPORT(__imp__NetDll_recvfrom, rex::kernel::xam::NetDll_recvfrom_entry)
REX_EXPORT(__imp__NetDll_send, rex::kernel::xam::NetDll_send_entry)
REX_EXPORT(__imp__NetDll_sendto, rex::kernel::xam::NetDll_sendto_entry)
REX_EXPORT(__imp__NetDll___WSAFDIsSet, rex::kernel::xam::NetDll___WSAFDIsSet_entry)
REX_EXPORT(__imp__NetDll_WSASetLastError, rex::kernel::xam::NetDll_WSASetLastError_entry)
REX_EXPORT(__imp__NetDll_WSAStartupEx, rex::kernel::xam::NetDll_WSAStartupEx_entry)
REX_EXPORT(__imp__NetDll_XNetStartupEx, rex::kernel::xam::NetDll_XNetStartupEx_entry)
REX_EXPORT(__imp__NetDll_getsockname, rex::kernel::xam::NetDll_getsockname_entry)
REX_EXPORT(__imp__NetDll_getpeername, rex::kernel::xam::NetDll_getpeername_entry)
REX_EXPORT(__imp__NetDll_getsockopt, rex::kernel::xam::NetDll_getsockopt_entry)
REX_EXPORT(__imp__NetDll_XHttpStartup, rex::kernel::xam::NetDll_XHttpStartup_entry)
REX_EXPORT(__imp__NetDll_XHttpOpen, rex::kernel::xam::NetDll_XHttpOpen_entry)
REX_EXPORT(__imp__NetDll_XNetCreateKey, rex::kernel::xam::NetDll_XNetCreateKey_entry)
REX_EXPORT(__imp__NetDll_XNetRegisterKey, rex::kernel::xam::NetDll_XNetRegisterKey_entry)
REX_EXPORT(__imp__NetDll_XNetUnregisterKey, rex::kernel::xam::NetDll_XNetUnregisterKey_entry)
REX_EXPORT(__imp__XNetLogonGetMachineID, rex::kernel::xam::XNetLogonGetMachineID_entry)
REX_EXPORT(__imp__XampXAuthStartup, rex::kernel::xam::XampXAuthStartup_entry)
REX_EXPORT(__imp__XampXAuthShutdown, rex::kernel::xam::XampXAuthShutdown_entry)
REX_EXPORT(__imp__XampXAuthGetTitleBuffer, rex::kernel::xam::XampXAuthGetTitleBuffer_entry)

REX_EXPORT_STUB(__imp__NetDll_UpnpActionCalculateWorkBufferSize);
REX_EXPORT_STUB(__imp__NetDll_UpnpActionCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpActionGetResults);
REX_EXPORT_STUB(__imp__NetDll_UpnpCleanup);
REX_EXPORT_STUB(__imp__NetDll_UpnpCloseHandle);
REX_EXPORT_STUB(__imp__NetDll_UpnpDescribeCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpDescribeGetResults);
REX_EXPORT_STUB(__imp__NetDll_UpnpDoWork);
REX_EXPORT_STUB(__imp__NetDll_UpnpEventCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpEventGetCurrentState);
REX_EXPORT_STUB(__imp__NetDll_UpnpEventUnsubscribe);
REX_EXPORT_STUB(__imp__NetDll_UpnpSearchCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpSearchGetDevices);
REX_EXPORT_STUB(__imp__NetDll_UpnpStartup);
REX_EXPORT(__imp__NetDll_WSACancelOverlappedIO, rex::kernel::xam::NetDll_WSACancelOverlappedIO_entry)
REX_EXPORT_STUB(__imp__NetDll_WSAEventSelect);
REX_EXPORT(__imp__NetDll_WSAGetOverlappedResult, rex::kernel::xam::NetDll_WSAGetOverlappedResult_entry)
REX_EXPORT_STUB(__imp__NetDll_WSARecv);
REX_EXPORT_STUB(__imp__NetDll_WSASend);
REX_EXPORT_STUB(__imp__NetDll_XHttpCloseHandle);
REX_EXPORT_STUB(__imp__NetDll_XHttpConnect);
REX_EXPORT_STUB(__imp__NetDll_XHttpCrackUrl);
REX_EXPORT_STUB(__imp__NetDll_XHttpCrackUrlW);
REX_EXPORT_STUB(__imp__NetDll_XHttpCreateUrl);
REX_EXPORT_STUB(__imp__NetDll_XHttpCreateUrlW);
REX_EXPORT_STUB(__imp__NetDll_XHttpDoWork);
REX_EXPORT_STUB(__imp__NetDll_XHttpGetPerfCounters);
REX_EXPORT_STUB(__imp__NetDll_XHttpOpenRequest);
REX_EXPORT_STUB(__imp__NetDll_XHttpOpenRequestUsingMemory);
REX_EXPORT_STUB(__imp__NetDll_XHttpQueryAuthSchemes);
REX_EXPORT_STUB(__imp__NetDll_XHttpQueryHeaders);
REX_EXPORT_STUB(__imp__NetDll_XHttpQueryOption);
REX_EXPORT_STUB(__imp__NetDll_XHttpReadData);
REX_EXPORT_STUB(__imp__NetDll_XHttpReceiveResponse);
REX_EXPORT_STUB(__imp__NetDll_XHttpResetPerfCounters);
REX_EXPORT_STUB(__imp__NetDll_XHttpSendRequest);
REX_EXPORT_STUB(__imp__NetDll_XHttpSetCredentials);
REX_EXPORT_STUB(__imp__NetDll_XHttpSetOption);
REX_EXPORT_STUB(__imp__NetDll_XHttpSetStatusCallback);
REX_EXPORT_STUB(__imp__NetDll_XHttpShutdown);
REX_EXPORT_STUB(__imp__NetDll_XHttpWriteData);
REX_EXPORT_STUB(__imp__NetDll_XNetConnect);
REX_EXPORT_STUB(__imp__NetDll_XNetDnsReverseLookup);
REX_EXPORT_STUB(__imp__NetDll_XNetDnsReverseRelease);
REX_EXPORT_STUB(__imp__NetDll_XNetGetConnectStatus);
REX_EXPORT_STUB(__imp__NetDll_XNetGetSystemLinkPort);
REX_EXPORT_STUB(__imp__NetDll_XNetGetXnAddrPlatform);
REX_EXPORT_STUB(__imp__NetDll_XNetInAddrToServer);
REX_EXPORT_STUB(__imp__NetDll_XNetQosGetListenStats);
REX_EXPORT_STUB(__imp__NetDll_XNetQosLookup);
REX_EXPORT_STUB(__imp__NetDll_XNetReplaceKey);
REX_EXPORT_STUB(__imp__NetDll_XNetServerToInAddr);
REX_EXPORT_STUB(__imp__NetDll_XNetSetOpt);
REX_EXPORT_STUB(__imp__NetDll_XNetTsAddrToInAddr);
REX_EXPORT_STUB(__imp__NetDll_XNetUnregisterInAddr);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadContinue);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadGetParseTime);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadGetReceivedDataSize);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadStart);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadStop);
REX_EXPORT_STUB(__imp__NetDll_XnpCapture);
REX_EXPORT_STUB(__imp__NetDll_XnpConfig);
REX_EXPORT_STUB(__imp__NetDll_XnpConfigUPnP);
REX_EXPORT_STUB(__imp__NetDll_XnpConfigUPnPPortAndExternalAddr);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptRecv);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptSetCallbacks);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptSetExtendedReceiveCallback);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptXmit);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptXmitAsIp);
REX_EXPORT_STUB(__imp__NetDll_XnpGetActiveSocketList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetConfigStatus);
REX_EXPORT_STUB(__imp__NetDll_XnpGetKeyList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetQosLookupList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetSecAssocList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetVlanXboxName);
REX_EXPORT_STUB(__imp__NetDll_XnpLoadConfigParams);
REX_EXPORT_STUB(__imp__NetDll_XnpLoadMachineAccount);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonClearChallenge);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonClearQEvent);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetChallenge);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetQFlags);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetQVals);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetStatus);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetChallengeResponse);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetPState);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetQEvent);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetQFlags);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetQVals);
REX_EXPORT_STUB(__imp__NetDll_XnpNoteSystemTime);
REX_EXPORT_STUB(__imp__NetDll_XnpPersistTitleState);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistoryGetAggregateMeasurement);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistoryGetEntries);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistoryLoad);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistorySaveMeasurements);
REX_EXPORT_STUB(__imp__NetDll_XnpRegisterKeyForCallerType);
REX_EXPORT_STUB(__imp__NetDll_XnpReplaceKeyForCallerType);
REX_EXPORT_STUB(__imp__NetDll_XnpSaveConfigParams);
REX_EXPORT_STUB(__imp__NetDll_XnpSaveMachineAccount);
REX_EXPORT_STUB(__imp__NetDll_XnpSetVlanXboxName);
REX_EXPORT_STUB(__imp__NetDll_XnpToolIpProxyInject);
REX_EXPORT_STUB(__imp__NetDll_XnpToolSetCallbacks);
REX_EXPORT_STUB(__imp__NetDll_XnpUnregisterKeyForCallerType);
REX_EXPORT_STUB(__imp__NetDll_XnpUpdateConfigParams);
