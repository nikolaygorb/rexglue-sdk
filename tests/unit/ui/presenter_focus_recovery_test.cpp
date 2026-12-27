/**
 * @file        ui/presenter_focus_recovery_test.cpp
 * @brief       A window that gets the focus retries a connection to its surface
 *              that failed before, and a paint queued for one window does not
 *              hold back the first paint of the next
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Adapted from FH1-ReImagined/ReIGlue 1670
 *              (tests/presenter_focus_recovery_test.cpp).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <functional>
#include <memory>

#include <rex/platform.h>
#include <rex/ui/presenter.h>
#include <rex/ui/surface.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include "ui/test_windowed_app.h"

#if REX_PLATFORM_WIN32
#include <Windows.h>
#endif

namespace {

using namespace rex::ui;
using rex::ui::test::TestAppContext;

// No GPU and no display: the surface has an area only while `ready`.
class FakeSurface final : public Surface {
 public:
  explicit FakeSurface(const bool& ready) : ready_(ready) {}
  TypeIndex GetType() const override { return kTypeIndex_XcbWindow; }

 protected:
  bool GetSizeImpl(uint32_t& width_out, uint32_t& height_out) const override {
    width_out = ready_ ? 1280 : 0;
    height_out = ready_ ? 720 : 0;
    return true;
  }

 private:
  const bool& ready_;
};

class FakeWindow final : public Window {
 public:
  explicit FakeWindow(WindowedAppContext& context) : Window(context, "focus", 1280, 720) {}
  ~FakeWindow() override { EnterDestructor(); }

  void Focus(bool focused) {
    WindowDestructionReceiver receiver(this);
    OnFocusUpdate(focused, receiver);
  }
  void Restore() {
    WindowDestructionReceiver receiver(this);
    OnRestored(receiver);
  }
  // Runs the queued paints, a few at most so a paint that keeps asking for
  // another one fails the test instead of hanging it.
  bool Pump() {
    for (int i = 0; pending && i < 5; ++i) {
      pending = false;
      OnPaint();
    }
    return !pending;
  }

#if REX_PLATFORM_WIN32
  // The presenter paints only a window that is on a monitor.
  void* GetNativeWindowHandle() const override { return GetDesktopWindow(); }
#endif

  bool ready = true;
  bool pending = false;

 protected:
  bool OpenImpl() override { return true; }
  void RequestCloseImpl() override {}
  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags) override {
    return std::make_unique<FakeSurface>(ready);
  }
  void RequestPaintImpl() override { pending = true; }
};

class FakePresenter final : public Presenter {
 public:
  using ConnectResult = SurfacePaintConnectResult;

  explicit FakePresenter(bool implicit_vsync)
      : Presenter(HostGpuLossCallback()), implicit_vsync_(implicit_vsync) {}

  Surface::TypeFlags GetSupportedSurfaceTypes() const override {
    return Surface::kTypeFlag_XcbWindow;
  }
  bool CaptureGuestOutput(RawImage&) override { return false; }

  // A guest frame.
  void Frame() {
    RefreshGuestOutput(1280, 720, 16, 9, [](GuestOutputRefreshContext&) { return true; });
  }

  int attempts = 0;
  int paints = 0;
  bool outdated = false;
  ConnectResult result = ConnectResult::kSuccess;

 protected:
  SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(
      Surface&, uint32_t, uint32_t, bool, bool& is_vsync_implicit_out) override {
    ++attempts;
    is_vsync_implicit_out = implicit_vsync_;
    return result;
  }
  void DisconnectPaintingFromSurfaceFromUIThreadImpl() override {}
  bool RefreshGuestOutputImpl(uint32_t, uint32_t, uint32_t,
                              std::function<bool(GuestOutputRefreshContext&)>, bool&) override {
    return true;
  }
  PaintResult PaintAndPresentImpl(bool) override {
    if (outdated) {
      return PaintResult::kNotPresentedConnectionOutdated;
    }
    ++paints;
    return PaintResult::kPresented;
  }

 private:
  // The UI thread presents guest frames with it, the guest output thread without.
  bool implicit_vsync_;
};

bool HasMonitor() {
#if REX_PLATFORM_WIN32
  return MonitorFromWindow(GetDesktopWindow(), MONITOR_DEFAULTTONULL) != nullptr;
#else
  return true;
#endif
}

void CheckRecovery(bool implicit_vsync, bool connection_fails) {
  CAPTURE(implicit_vsync, connection_fails);
  TestAppContext context;
  FakePresenter presenter(implicit_vsync);
  FakeWindow window(context);
  window.SetPresenter(&presenter);
  REQUIRE(window.Open());
  REQUIRE(window.Pump());
  const int paints = presenter.paints;

  // With a working connection the focus changes nothing: no new swapchain and
  // no frame presented twice, which a frame generator would see.
  window.Focus(true);
  window.Focus(false);
  CHECK(presenter.attempts == 1);
  CHECK(presenter.paints == paints);
  CHECK_FALSE(window.pending);

  // Minimized: the present finds the connection outdated, the surface has no area.
  window.ready = false;
  presenter.outdated = true;
  presenter.Frame();
  REQUIRE(window.Pump());
  presenter.outdated = false;

  // The restore comes too early, or the connection can't be made yet.
  window.ready = connection_fails;
  if (connection_fails) {
    presenter.result = FakePresenter::ConnectResult::kFailure;
  }
  window.Restore();
  REQUIRE(window.Pump());
  CHECK(presenter.attempts == (connection_fails ? 2 : 1));

  // Now it could be, but guest frames alone don't ask for it.
  window.ready = true;
  presenter.result = FakePresenter::ConnectResult::kSuccess;
  presenter.Frame();
  CHECK_FALSE(window.pending);
  CHECK(presenter.paints == paints);

  const int attempts = presenter.attempts;
  window.Focus(true);
  REQUIRE(window.Pump());
  CHECK(presenter.attempts == attempts + 1);
  CHECK(presenter.paints == paints + 1);

  // Connected again: later focus changes do nothing, guest frames are shown.
  window.Focus(false);
  window.Focus(true);
  CHECK(presenter.attempts == attempts + 1);
  CHECK_FALSE(window.pending);
  presenter.Frame();
  REQUIRE(window.Pump());
  CHECK(presenter.paints == paints + 2);
}

// The focus retries the connection before the listeners run, and one of them
// moves the presenter to another window. The paint queued for the first window
// can't stand for the one the second window needs.
void CheckMoveOnFocus(bool implicit_vsync) {
  CAPTURE(implicit_vsync);
  TestAppContext context;
  FakePresenter presenter(implicit_vsync);
  FakeWindow source(context);
  FakeWindow target(context);
  presenter.result = FakePresenter::ConnectResult::kFailure;
  source.SetPresenter(&presenter);
  REQUIRE(source.Open());
  REQUIRE(target.Open());

  struct MoveOnFocus final : WindowListener {
    MoveOnFocus(Window& target, Presenter& presenter) : target_(target), presenter_(presenter) {}
    void OnGotFocus(UISetupEvent&) override { target_.SetPresenter(&presenter_); }
    Window& target_;
    Presenter& presenter_;
  } move(target, presenter);
  source.AddListener(&move);
  presenter.result = FakePresenter::ConnectResult::kSuccess;
  source.Focus(true);
  source.RemoveListener(&move);

  CHECK(source.pending);
  CHECK(target.pending);
  REQUIRE(source.Pump());
  CHECK(presenter.paints == 0);
  REQUIRE(target.Pump());
  CHECK(presenter.paints == 1);
  presenter.Frame();
  REQUIRE(target.Pump());
  CHECK(presenter.paints == 2);
}

}  // namespace

TEST_CASE("The focus reconnects a surface that a restore could not", "[ui][presenter]") {
  if (!HasMonitor()) {
    SKIP("No monitor");
  }
  for (bool implicit_vsync : {false, true}) {
    CheckRecovery(implicit_vsync, false);
    CheckRecovery(implicit_vsync, true);
  }
}

TEST_CASE("The focus does not retry a surface reported as unusable", "[ui][presenter]") {
  if (!HasMonitor()) {
    SKIP("No monitor");
  }
  for (bool unusable : {false, true}) {
    CAPTURE(unusable);
    TestAppContext context;
    FakePresenter presenter(false);
    presenter.result = unusable ? FakePresenter::ConnectResult::kFailureSurfaceUnusable
                                : FakePresenter::ConnectResult::kFailure;
    FakeWindow window(context);
    window.SetPresenter(&presenter);
    REQUIRE(window.Open());
    REQUIRE(presenter.attempts == 1);
    window.Focus(true);
    window.Focus(true);  // Already focused.
    presenter.Frame();
    CHECK(presenter.attempts == (unusable ? 1 : 2));
    CHECK_FALSE(window.pending);
    CHECK(presenter.paints == 0);
  }
}

TEST_CASE("A paint queued for the old window does not stop the new one's", "[ui][presenter]") {
  if (!HasMonitor()) {
    SKIP("No monitor");
  }
  CheckMoveOnFocus(false);
  CheckMoveOnFocus(true);
}
