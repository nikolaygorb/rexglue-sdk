/**
 * @brief Guest Winsock datagram completion layout and publication.
 * @copyright Copyright (c) 2026 ReXGlue fork contributors
 * @license BSD 3-Clause License
 */
#pragma once

#include <span>

#include <rex/types.h>

namespace rex::system {
class XEvent;
struct XSOCKADDR_IN;
}  // namespace rex::system

namespace rex::kernel::xam {

struct XWSAOVERLAPPED {
  rex::be<uint32_t> internal;
  rex::be<uint32_t> internal_high;
  union {
    struct {
      rex::be<uint32_t> low;
      rex::be<uint32_t> high;
    } offset;
    rex::be<uint32_t> pointer;
  };
  rex::be<uint32_t> event_handle;
};
static_assert(sizeof(XWSAOVERLAPPED) == 20);

// The caller holds the global critical region until the event is signalled.
void CompleteDatagramReceive(uint32_t error, std::span<const uint8_t> data,
                            std::span<const std::span<uint8_t>> buffers,
                            const system::XSOCKADDR_IN& source, system::XSOCKADDR_IN* from_addr,
                            rex::be<uint32_t>* from_len, XWSAOVERLAPPED& overlapped,
                            system::XEvent* event);

// The host has a datagram as soon as its sendto returns, so the request is
// complete then. The caller holds the global critical region.
void CompleteDatagramSend(uint32_t bytes, XWSAOVERLAPPED& overlapped, system::XEvent* event);

// WSAWaitForMultipleEvents' limit in milliseconds as the kernel's: 100 ns ticks,
// negative for a time from now. WSA_INFINITE is no limit at all, not a value here.
constexpr uint64_t WsaTimeoutToTicks(uint32_t milliseconds) {
  return static_cast<uint64_t>(-(static_cast<int64_t>(milliseconds) * 10000));
}

}  // namespace rex::kernel::xam
