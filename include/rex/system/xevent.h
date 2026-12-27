#pragma once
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

#include <rex/thread/mutex.h>

#include <rex/system/xobject.h>
#include <rex/system/xtypes.h>
#include <rex/thread.h>

namespace rex::system {

// https://www.nirsoft.net/kernel_struct/vista/KEVENT.html
struct X_KEVENT {
  X_DISPATCH_HEADER header;
};
static_assert_size(X_KEVENT, 0x10);

class XEvent : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Event;

  explicit XEvent(KernelState* kernel_state, bool host_object = false);
  ~XEvent() override;

  void Initialize(bool manual_reset, bool initial_state);
  void InitializeNative(void* native_ptr, X_DISPATCH_HEADER* header);

  void Query(uint32_t* out_type, uint32_t* out_state);

  int32_t Set(uint32_t priority_increment, bool wait);
  int32_t Pulse(uint32_t priority_increment, bool wait);
  int32_t Reset();
  void Clear();

  bool Save(stream::ByteStream* stream) override;
  static object_ref<XEvent> Restore(KernelState* kernel_state, stream::ByteStream* stream);

 protected:
  rex::thread::WaitHandle* GetWaitHandle() override { return event_.get(); }
  void WaitCallback() override;
  void SyncFromGuest() override;

 private:
  friend struct XEventTestAccess;
  // Reads the pending host signal under the global region, restoring a
  // consumed auto-reset signal before returning.
  bool QueryHostSignal();
  // Writes the guest header's signal state (under global_critical_region_).
  void SetGuestSignalState(uint32_t signal_state);

  bool manual_reset_ = false;
  std::unique_ptr<rex::thread::Event> event_;

  // The guest header's signal state follows the host event, so a title that
  // reads or writes it directly sees the same (canary dcf2994ea).
  // A header access may fault into the memory watch handler, which takes this
  // region. Use the same recursive region as SyncFromGuest's callers to avoid
  // acquiring it while holding a private mutex in the opposite order.
  rex::thread::global_critical_region global_critical_region_;
  bool host_signaled_ = false;
};

}  // namespace rex::system
