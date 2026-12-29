#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <rex/cvar.h>
#include <rex/input/button_icons.h>
#include <rex/input/device_assignment.h>
#include <rex/input/input_system.h>
#include <rex/input/button_tap_latch.h>

// The X_STATUS_* / X_ERROR_* macros cast through these unqualified, so
// FakeDriver cannot match the base class signatures without them.
using rex::X_RESULT;
using rex::X_STATUS;

using rex::input::DeviceAssignment;
using rex::input::DeviceId;
using rex::input::DeviceInfo;
using rex::input::InputDriver;
using rex::input::InputSystem;
using rex::input::SharedAssignment;
using rex::input::SlotAssignment;
using rex::input::X_INPUT_CAPABILITIES;
using rex::input::X_INPUT_GAMEPAD_A;
using rex::input::X_INPUT_GAMEPAD_B;
using rex::input::X_INPUT_KEYSTROKE;
using rex::input::X_INPUT_STATE;
using rex::input::X_INPUT_VIBRATION;

namespace {

DeviceInfo Pad(uint64_t id, uint32_t ordinal) {
  DeviceInfo info;
  info.id = static_cast<DeviceId>(id);
  info.ordinal = ordinal;
  return info;
}

std::vector<DeviceId> For(const DeviceAssignment& a, uint32_t user) {
  std::vector<DeviceId> out;
  a.DevicesForUser(user, out);
  return out;
}

/// Exercises assignment with no SDL, window, or OS behind it.
class FakeDriver final : public InputDriver {
 public:
  FakeDriver() : InputDriver(nullptr, 0) {}

  X_STATUS Setup() override { return X_STATUS_SUCCESS; }

  void Add(uint64_t id, bool synthetic = false, bool playstation = false) {
    DeviceInfo info;
    info.id = static_cast<DeviceId>(id);
    info.synthetic = synthetic;
    info.playstation = playstation;
    // Past the small-string buffer, so rebuilding the device list touches the heap.
    info.name = "Fake controller #" + std::to_string(id);
    devices_.push_back(info);
    states_[static_cast<DeviceId>(id)] = {};
  }

  void Remove(uint64_t id) {
    std::erase_if(devices_, [&](const DeviceInfo& d) { return d.id == static_cast<DeviceId>(id); });
    states_.erase(static_cast<DeviceId>(id));
    taps_.erase(static_cast<DeviceId>(id));
  }

  void SetButtons(uint64_t id, uint16_t buttons) {
    states_[static_cast<DeviceId>(id)].gamepad.buttons = buttons;
  }

  void Tap(uint64_t id, uint16_t buttons) {
    taps_[static_cast<DeviceId>(id)].Press(buttons);
  }

  void DiscardPendingState() override {
    for (auto& [id, tap] : taps_) {
      tap.Clear();
    }
  }

  void QueueKeystroke(uint64_t id, uint16_t vk) {
    X_INPUT_KEYSTROKE ks = {};
    ks.virtual_key = vk;
    keystrokes_[static_cast<DeviceId>(id)] = ks;
  }

  void EnumerateDevices(std::vector<DeviceInfo>& out) override {
    ++enumerations_;
    out = devices_;
  }

  size_t enumerations() const { return enumerations_; }

  X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) override {
    return ReadState(id, out_state, false);
  }

  X_RESULT GetDeviceStateForUI(DeviceId id, X_INPUT_STATE* out_state) override {
    return ReadState(id, out_state, true);
  }

  X_RESULT ReadState(DeviceId id, X_INPUT_STATE* out_state, bool ui) {
    auto it = states_.find(id);
    if (it == states_.end()) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    *out_state = it->second;
    out_state->gamepad.buttons = taps_[id].Read(out_state->gamepad.buttons, ui);
    return X_ERROR_SUCCESS;
  }

  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t, X_INPUT_CAPABILITIES* out) override {
    if (states_.find(id) == states_.end()) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    *out = {};
    // Stamp the id so the test can tell which device answered.
    out->sub_type = static_cast<uint8_t>(id);
    return X_ERROR_SUCCESS;
  }

  X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION*) override {
    ++vibration_calls;
    return states_.count(id) ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
  }

  void StopVibrationForExit() override { ++stop_calls; }
  unsigned vibration_calls = 0;
  unsigned stop_calls = 0;

  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t, X_INPUT_KEYSTROKE* out) override {
    if (states_.find(id) == states_.end()) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    auto it = keystrokes_.find(id);
    if (it == keystrokes_.end()) {
      return X_ERROR_EMPTY;
    }
    *out = it->second;
    return X_ERROR_SUCCESS;
  }

 private:
  std::vector<DeviceInfo> devices_;
  size_t enumerations_ = 0;
  std::map<DeviceId, X_INPUT_STATE> states_;
  std::map<DeviceId, rex::input::ButtonTapLatch> taps_;
  std::map<DeviceId, X_INPUT_KEYSTROKE> keystrokes_;
};

std::unique_ptr<InputSystem> SharedSystem(FakeDriver** out_driver) {
  auto driver = std::make_unique<FakeDriver>();
  *out_driver = driver.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(driver));
  system->SetDeviceAssignment(std::make_unique<SharedAssignment>());
  return system;
}

}  // namespace

TEST_CASE("Final input exit stops the drivers and rejects later vibration requests", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  X_INPUT_VIBRATION vibration{};
  vibration.left_motor_speed = 100;
  REQUIRE(system->SetState(0, &vibration) == X_ERROR_SUCCESS);
  REQUIRE(driver->vibration_calls == 1);
  system->StopVibrationForExit();
  CHECK(driver->stop_calls == 1);
  CHECK(system->SetState(0, &vibration) == X_ERROR_SUCCESS);
  CHECK(driver->vibration_calls == 1);
}

TEST_CASE("SharedAssignment puts every device on user 0", "[input]") {
  SharedAssignment shared;
  shared.OnDevicesChanged({Pad(10, 0), Pad(11, 1)});

  REQUIRE(For(shared, 0) ==
          std::vector<DeviceId>{static_cast<DeviceId>(10), static_cast<DeviceId>(11)});
  REQUIRE(For(shared, 1).empty());
}

TEST_CASE("SlotAssignment does not renumber survivors when a pad is unplugged", "[input]") {
  SlotAssignment slots;
  slots.OnDevicesChanged({Pad(10, 0), Pad(11, 1)});
  slots.OnDevicesChanged({Pad(11, 1)});

  REQUIRE(For(slots, 0).empty());
  REQUIRE(For(slots, 1) == std::vector<DeviceId>{static_cast<DeviceId>(11)});
}

TEST_CASE("Both controllers reach one guest user", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  driver->SetButtons(1, X_INPUT_GAMEPAD_A);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);

  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == (X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_B));
}

TEST_CASE("Automatic button icons follow the device in hand", "[input][button_icons]") {
  using rex::input::ButtonIconSet;
  using rex::input::GetButtonIconSet;
  FakeDriver* fake = nullptr;
  auto system = SharedSystem(&fake);
  fake->Add(1);
  fake->Add(2, false, true);
  fake->Add(3, true);
  rex::input::StartButtonIcons();
  REQUIRE(rex::cvar::SetFlagByName("button_icons", "auto"));

  X_INPUT_STATE state = {};
  auto press = [&](uint16_t xbox, uint16_t playstation, uint16_t keyboard) {
    fake->SetButtons(1, xbox);
    fake->SetButtons(2, playstation);
    fake->SetButtons(3, keyboard);
    system->GetState(0, &state);
    return GetButtonIconSet();
  };
  CHECK(press(0, X_INPUT_GAMEPAD_A, 0) == ButtonIconSet::kPlayStation);
  // Nothing pressed: whoever was last.
  CHECK(press(0, 0, 0) == ButtonIconSet::kPlayStation);
  CHECK(press(0, 0, X_INPUT_GAMEPAD_A) == ButtonIconSet::kKeyboard);

  // Two devices at once: no change, or the icons would be made on every poll.
  const uint32_t generation = rex::input::GetButtonIconGeneration();
  CHECK(press(X_INPUT_GAMEPAD_A, 0, X_INPUT_GAMEPAD_A) == ButtonIconSet::kKeyboard);
  CHECK(press(X_INPUT_GAMEPAD_A, X_INPUT_GAMEPAD_A, X_INPUT_GAMEPAD_A) == ButtonIconSet::kKeyboard);
  CHECK(rex::input::GetButtonIconGeneration() == generation);
  CHECK(press(X_INPUT_GAMEPAD_A, 0, 0) == ButtonIconSet::kOriginal);

  rex::cvar::SetFlagByName("button_icons", "auto");
}

TEST_CASE("Unplugging one controller leaves the other working", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);

  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  driver->Remove(1);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
}

TEST_CASE("Opposite D-pad directions cancel across merged controllers", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  driver->SetButtons(1, rex::input::X_INPUT_GAMEPAD_DPAD_UP | X_INPUT_GAMEPAD_A);
  driver->SetButtons(2, rex::input::X_INPUT_GAMEPAD_DPAD_DOWN | rex::input::X_INPUT_GAMEPAD_DPAD_LEFT);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == (X_INPUT_GAMEPAD_A | rex::input::X_INPUT_GAMEPAD_DPAD_LEFT));
}

TEST_CASE("A short button press reaches the game despite intervening UI reads", "[input]") {
  rex::input::ButtonTapLatch latch;
  latch.Press(X_INPUT_GAMEPAD_A);
  CHECK(latch.Read(0, true) == X_INPUT_GAMEPAD_A);
  CHECK(latch.Read(0, true) == 0);
  CHECK(latch.Read(0, false) == X_INPUT_GAMEPAD_A);
  CHECK(latch.Read(0, false) == 0);
  latch.Press(X_INPUT_GAMEPAD_B);
  CHECK(latch.Read(X_INPUT_GAMEPAD_B, false) == X_INPUT_GAMEPAD_B);
  CHECK(latch.Read(0, false) == 0);
  latch.Press(X_INPUT_GAMEPAD_A);
  latch.Clear();
  CHECK(latch.Read(0, false) == 0);
  CHECK(latch.Read(0, true) == 0);
}

TEST_CASE("Dialogs read the gamepads without the keyboard standing in for one", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1, /*synthetic=*/true);
  driver->SetButtons(1, X_INPUT_GAMEPAD_A);
  X_INPUT_STATE state = {};
  CHECK(system->GetPadStateForUI(&state) == X_ERROR_DEVICE_NOT_CONNECTED);
  CHECK(static_cast<uint16_t>(state.gamepad.buttons) == 0);

  // Any player's, also while the dialog keeps them from the title.
  driver->Add(10);
  driver->Add(11);
  driver->SetButtons(11, X_INPUT_GAMEPAD_B);
  system->AddUIInputBlocker();
  REQUIRE(system->GetPadStateForUI(&state) == X_ERROR_SUCCESS);
  CHECK(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(static_cast<uint16_t>(state.gamepad.buttons) == 0);
  // The press that closes the dialog stays with it.
  system->RemoveUIInputBlocker();
  driver->SetButtons(1, 0);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(static_cast<uint16_t>(state.gamepad.buttons) == 0);
}

TEST_CASE("InputSystem routes guest and UI taps independently across overlays", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  X_INPUT_STATE state = {};
  driver->Tap(1, X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetStateForUI(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == 0);

  system->AddUIInputBlocker();
  driver->Tap(1, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == 0);
  REQUIRE(system->GetStateForUI(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
  driver->Tap(1, X_INPUT_GAMEPAD_B);
  system->RemoveUIInputBlocker();
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == 0);
  driver->Tap(1, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
}

TEST_CASE("An unchanged device list still polls live state and hotplug",
          "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  driver->SetButtons(1, X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetStateForUI(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);
  driver->SetButtons(1, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
  CHECK(driver->enumerations() == 3);
  driver->Remove(1);
  CHECK(system->GetState(0, &state) == X_ERROR_DEVICE_NOT_CONNECTED);
  driver->Add(2);
  driver->SetButtons(2, X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);
}

TEST_CASE("Capabilities follow the controller in hand", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);

  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  X_INPUT_CAPABILITIES caps = {};
  REQUIRE(system->GetCapabilities(0, 0, &caps) == X_ERROR_SUCCESS);
  REQUIRE(caps.sub_type == 2);
}

TEST_CASE("A keystroke from the second controller reaches the guest", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  driver->QueueKeystroke(2, 0x5800);

  X_INPUT_KEYSTROKE ks = {};
  REQUIRE(system->GetKeystroke(0, 0, &ks) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(ks.virtual_key) == 0x5800);
}

TEST_CASE("Pads enumerated out of ordinal order keep their guest users", "[input]") {
  auto owned = std::make_unique<FakeDriver>();
  FakeDriver* driver = owned.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(owned));
  system->SetDeviceAssignment(std::make_unique<SlotAssignment>());

  // A synthetic stand-in, then two pads; the first is replugged as pad 3, which
  // takes the free ordinal 0 but enumerates after pad 2 (ordinal 1). The
  // unchanged list is then kept across polls (matched by id, not position).
  driver->Add(9, true);
  driver->Add(1);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  driver->Add(2);
  REQUIRE(system->GetState(1, &state) == X_ERROR_SUCCESS);
  driver->Remove(1);
  driver->Add(3);
  for (int poll = 0; poll < 3; ++poll) {
    driver->SetButtons(3, poll & 1 ? X_INPUT_GAMEPAD_B : X_INPUT_GAMEPAD_A);
    driver->SetButtons(2, poll & 1 ? X_INPUT_GAMEPAD_A : X_INPUT_GAMEPAD_B);
    REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
    CHECK(uint16_t(state.gamepad.buttons) == (poll & 1 ? X_INPUT_GAMEPAD_B : X_INPUT_GAMEPAD_A));
    REQUIRE(system->GetState(1, &state) == X_ERROR_SUCCESS);
    CHECK(uint16_t(state.gamepad.buttons) == (poll & 1 ? X_INPUT_GAMEPAD_A : X_INPUT_GAMEPAD_B));
  }

  // A later unplug is still seen, and the survivor keeps its user.
  driver->Remove(2);
  CHECK(system->GetState(1, &state) == X_ERROR_DEVICE_NOT_CONNECTED);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  CHECK(uint16_t(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);
}

TEST_CASE("A reconnected pad comes back to guest user 0", "[input]") {
  auto owned = std::make_unique<FakeDriver>();
  FakeDriver* driver = owned.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(owned));
  system->SetDeviceAssignment(std::make_unique<SlotAssignment>());

  driver->Add(1);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  // Replugging arrives as a new device id, not as the old one coming back.
  driver->Remove(1);
  driver->Add(2);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
}

TEST_CASE("A synthetic device does not push the first pad off guest user 0", "[input]") {
  auto owned = std::make_unique<FakeDriver>();
  FakeDriver* driver = owned.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(owned));
  system->SetDeviceAssignment(std::make_unique<SlotAssignment>());

  // The NOP stand-in is always present and enumerates before any pad connects.
  driver->Add(1, true);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  driver->Add(2);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(1, &state) == X_ERROR_DEVICE_NOT_CONNECTED);
}

TEST_CASE("Concurrent polls do not race on the device list", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);

  // Titles poll from several guest threads at once, and every poll rebuilds
  // the device list.
  constexpr int kThreads = 4;
  constexpr int kIterations = 5000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&system] {
      for (int i = 0; i < kIterations; i++) {
        X_INPUT_STATE state = {};
        system->GetState(0, &state);
        X_INPUT_CAPABILITIES caps = {};
        system->GetCapabilities(0, 0, &caps);
        X_INPUT_VIBRATION vibration = {};
        system->SetState(0, &vibration);
        X_INPUT_KEYSTROKE ks = {};
        system->GetKeystroke(0, 0, &ks);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
}
