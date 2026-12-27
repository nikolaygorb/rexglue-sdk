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

#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>
#include <utility>

#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/string.h>
#include <rex/system/flags.h>
#include <rex/system/kernel_state.h>

#include <imgui.h>

REXCVAR_DEFINE_BOOL(headless, false, "Kernel",
                    "Don't display any UI, using defaults for prompts as needed");
#include <rex/kernel/xam/dialog_input.h>
#include <rex/kernel/xam/private.h>
#include <rex/hook.h>
#include <rex/input/input_system.h>
#include <rex/types.h>
#include <rex/system/xtypes.h>
#include <rex/thread.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

namespace rex {
namespace kernel {
namespace xam {
using namespace rex::system;

// TODO(gibbed): This is all one giant WIP that seems to work better than the
// previous immediate synchronous completion of dialogs.
//
// The deferred execution of dialog handling is done in such a way that there is
// a pre-, peri- (completion), and post- callback steps.
//
// pre();
// result = completion();
// CompleteOverlapped(result);
// post();
//
// There are games that are batshit insane enough to wait for the X_OVERLAPPED
// to be completed (ie not X_ERROR_PENDING) before creating a listener to
// receive a notification, which is why we have distinct pre- and post- steps.
//
// We deliberately delay the XN_SYS_UI = false notification to give games time
// to create a listener (if they're insane enough do this).

extern std::atomic<int> xam_dialogs_shown_;

namespace {

// Holds guest input for as long as a dialog is on screen, so the title does
// not act on the presses driving it - including the one that dismisses it.
// Reads the gamepads for the dialog meanwhile, on a thread of its own: the
// drivers may run the window's events, which must not happen while drawing.
class ScopedGuestInputBlock {
 public:
  ScopedGuestInputBlock() {
    auto* runtime = REX_KERNEL_STATE()->emulator();
    input_system_ =
        runtime ? static_cast<rex::input::InputSystem*>(runtime->input_system()) : nullptr;
    if (input_system_) {
      input_system_->AddUIInputBlocker();
      reader_ = std::jthread([this](std::stop_token stop) {
        while (!stop.stop_requested()) {
          rex::input::X_INPUT_STATE state = {};
          input_system_->GetPadStateForUI(&state);
          pad_.Update(DialogButtons(state.gamepad.buttons, state.gamepad.thumb_lx,
                                    state.gamepad.thumb_ly));
          std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
      });
    }
  }
  ~ScopedGuestInputBlock() {
    if (input_system_) {
      reader_.request_stop();
      reader_.join();
      input_system_->RemoveUIInputBlocker();
    }
  }

  ScopedGuestInputBlock(const ScopedGuestInputBlock&) = delete;
  ScopedGuestInputBlock& operator=(const ScopedGuestInputBlock&) = delete;

  DialogPad& pad() { return pad_; }

 private:
  rex::input::InputSystem* input_system_ = nullptr;
  DialogPad pad_;
  std::jthread reader_;
};

}  // namespace

class XamDialog : public rex::ui::ImGuiDialog {
 public:
  ~XamDialog() override {
    if (pad_) {
      auto& io = GetIO();
      io.ConfigFlags &= ~added_config_;
      io.BackendFlags &= ~added_backend_;
      for (const auto& [button, key] : kPadKeys) {
        io.AddKeyEvent(key, false);
      }
      ImGui::SetNavCursorVisible(false);
    }
  }

  void set_close_callback(std::function<void()> close_callback) {
    close_callback_ = close_callback;
  }
  // Read until the dialog is gone.
  void set_pad(DialogPad* pad) { pad_ = pad; }

 protected:
  XamDialog(rex::ui::ImGuiDrawer* imgui_drawer) : rex::ui::ImGuiDialog(imgui_drawer) {}

  void OnClose() override {
    if (close_callback_) {
      close_callback_();
    }
  }

  void OnDraw(ImGuiIO& io) final {
    UpdateNavigation(io);
    OnDrawDialog(io);
  }
  virtual void OnDrawDialog(ImGuiIO& io) = 0;

  // B or Escape, which ImGui itself has no meaning for in a modal window.
  static bool CancelPressed() {
    return ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
  }

 private:
  static constexpr std::pair<uint16_t, ImGuiKey> kPadKeys[] = {
      {rex::input::X_INPUT_GAMEPAD_DPAD_UP, ImGuiKey_GamepadDpadUp},
      {rex::input::X_INPUT_GAMEPAD_DPAD_DOWN, ImGuiKey_GamepadDpadDown},
      {rex::input::X_INPUT_GAMEPAD_DPAD_LEFT, ImGuiKey_GamepadDpadLeft},
      {rex::input::X_INPUT_GAMEPAD_DPAD_RIGHT, ImGuiKey_GamepadDpadRight},
      {rex::input::X_INPUT_GAMEPAD_START, ImGuiKey_GamepadStart},
      {rex::input::X_INPUT_GAMEPAD_A, ImGuiKey_GamepadFaceDown},
      {rex::input::X_INPUT_GAMEPAD_B, ImGuiKey_GamepadFaceRight},
  };

  // Lets the gamepad and the keyboard move between the buttons and press them.
  // The title's own overlays share this ImGui context and are not made for it,
  // so it is on only while a dialog is there. Every frame, as another dialog
  // that closed may have taken it off.
  void UpdateNavigation(ImGuiIO& io) {
    if (!pad_) {
      return;
    }
    constexpr ImGuiConfigFlags kConfig =
        ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    added_config_ |= kConfig & ~io.ConfigFlags;
    io.ConfigFlags |= kConfig;
    added_backend_ |= ImGuiBackendFlags_HasGamepad & ~io.BackendFlags;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    const uint16_t buttons = pad_->Take();
    for (const auto& [button, key] : kPadKeys) {
      io.AddKeyEvent(key, (buttons & button) != 0);
    }
  }

  std::function<void()> close_callback_ = nullptr;
  DialogPad* pad_ = nullptr;
  ImGuiConfigFlags added_config_ = 0;
  ImGuiBackendFlags added_backend_ = 0;
};

// The dialog is made on the UI thread, together with what is done when it
// closes: it registers with the drawer at once, which draws on that thread
// (xenia-edge e735c9961). create_dialog runs after the request has returned.
template <typename T>
X_RESULT xeXamDispatchDialogEx(std::function<T*()> create_dialog,
                               std::function<X_RESULT(T*, uint32_t&, uint32_t&)> close_callback,
                               uint32_t overlapped) {
  auto pre = []() {
    // Broadcast XN_SYS_UI = true
    REX_KERNEL_STATE()->BroadcastNotification(0x9, true);
  };
  auto run = [create_dialog, close_callback](uint32_t& extended_error,
                                             uint32_t& length) -> X_RESULT {
    ScopedGuestInputBlock input_block;
    // Kept if there is no UI thread any more, or it takes the dialog away.
    X_RESULT result = X_ERROR_FUNCTION_FAILED;
    extended_error = X_ERROR_CANCELLED;
    length = 0;
    rex::thread::Fence fence;
    rex::ui::WindowedAppContext* app_context = REX_KERNEL_STATE()->emulator()->app_context();
    ++xam_dialogs_shown_;
    if (app_context && app_context->CallInUIThreadSynchronous([&]() {
          T* dialog = create_dialog();
          dialog->set_pad(&input_block.pad());
          dialog->set_close_callback([&, dialog]() {
            result = close_callback(dialog, extended_error, length);
          });
          dialog->Then(&fence);
        })) {
      fence.Wait();
    }
    --xam_dialogs_shown_;
    // dialog should be deleted at this point!
    return result;
  };
  auto post = []() {
    rex::thread::Sleep(std::chrono::milliseconds(100));
    // Broadcast XN_SYS_UI = false
    REX_KERNEL_STATE()->BroadcastNotification(0x9, false);
  };
  if (!overlapped) {
    pre();
    uint32_t extended_error, length;
    auto result = run(extended_error, length);
    post();
    // TODO(gibbed): do something with extended_error/length?
    return result;
  } else {
    REX_KERNEL_STATE()->CompleteOverlappedDeferredEx(run, overlapped, pre, post);
    return X_ERROR_IO_PENDING;
  }
}

template <typename T>
X_RESULT xeXamDispatchDialog(std::function<T*()> create_dialog,
                             std::function<X_RESULT(T*)> close_callback, uint32_t overlapped) {
  return xeXamDispatchDialogEx<T>(
      std::move(create_dialog),
      [close_callback](T* dialog, uint32_t& extended_error, uint32_t& length) -> X_RESULT {
        const X_RESULT result = close_callback(dialog);
        extended_error = static_cast<uint32_t>(result);
        length = 0;
        return result;
      },
      overlapped);
}

X_RESULT xeXamDispatchHeadless(std::function<X_RESULT()> run_callback, uint32_t overlapped) {
  auto pre = []() {
    REXKRNL_DEBUG("xeXamDispatchHeadless: Broadcasting XN_SYS_UI = true");
    // Broadcast XN_SYS_UI = true
    REX_KERNEL_STATE()->BroadcastNotification(0x9, true);
  };
  auto post = []() {
    rex::thread::Sleep(std::chrono::milliseconds(100));
    REXKRNL_DEBUG("xeXamDispatchHeadless: Broadcasting XN_SYS_UI = false");
    // Broadcast XN_SYS_UI = false
    REX_KERNEL_STATE()->BroadcastNotification(0x9, false);
  };
  if (!overlapped) {
    pre();
    auto result = run_callback();
    post();
    return result;
  } else {
    REX_KERNEL_STATE()->CompleteOverlappedDeferred(run_callback, overlapped, pre, post);
    return X_ERROR_IO_PENDING;
  }
}

X_RESULT xeXamDispatchHeadlessEx(std::function<X_RESULT(uint32_t&, uint32_t&)> run_callback,
                                 uint32_t overlapped) {
  auto pre = []() {
    // Broadcast XN_SYS_UI = true
    REX_KERNEL_STATE()->BroadcastNotification(0x9, true);
  };
  auto post = []() {
    rex::thread::Sleep(std::chrono::milliseconds(100));
    // Broadcast XN_SYS_UI = false
    REX_KERNEL_STATE()->BroadcastNotification(0x9, false);
  };
  if (!overlapped) {
    pre();
    uint32_t extended_error, length;
    auto result = run_callback(extended_error, length);
    post();
    // TODO(gibbed): do something with extended_error/length?
    return result;
  } else {
    REX_KERNEL_STATE()->CompleteOverlappedDeferredEx(run_callback, overlapped, pre, post);
    return X_ERROR_IO_PENDING;
  }
}

u32 XamIsUIActive_entry() {
  return xeXamIsUIActive();
}

class MessageBoxDialog : public XamDialog {
 public:
  MessageBoxDialog(rex::ui::ImGuiDrawer* imgui_drawer, std::string title, std::string description,
                   std::vector<std::string> buttons, uint32_t default_button)
      : XamDialog(imgui_drawer),
        title_(title),
        description_(description),
        buttons_(std::move(buttons)),
        default_button_(default_button),
        chosen_button_(default_button) {
    if (!title_.size()) {
      title_ = "Message Box";
    }
    if (buttons_.empty()) {
      buttons_.push_back("OK");
    }
  }

  uint32_t chosen_button() const { return chosen_button_; }
  bool cancelled() const { return cancelled_; }

  void OnDrawDialog(ImGuiIO& io) override {
    bool first_draw = false;
    if (!has_opened_) {
      ImGui::OpenPopup(title_.c_str());
      has_opened_ = true;
      first_draw = true;
    }
    if (ImGui::BeginPopupModal(title_.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      if (description_.size()) {
        ImGui::Text("%s", description_.c_str());
      }
      for (size_t i = 0; i < buttons_.size(); ++i) {
        // Two buttons may have the same text, or none.
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Button(buttons_[i].c_str())) {
          chosen_button_ = static_cast<uint32_t>(i);
          ImGui::CloseCurrentPopup();
          Close();
        }
        if (i == default_button_) {
          ImGui::SetItemDefaultFocus();
        }
        ImGui::PopID();
        ImGui::SameLine();
      }
      if (first_draw) {
        // The button A and Enter press is marked from the start.
        ImGui::SetNavCursorVisible(true);
      } else if (CancelPressed()) {
        cancelled_ = true;
        ImGui::CloseCurrentPopup();
        Close();
      }
      ImGui::Spacing();
      ImGui::Spacing();
      ImGui::EndPopup();
    } else {
      Close();
    }
  }

 private:
  bool has_opened_ = false;
  std::string title_;
  std::string description_;
  std::vector<std::string> buttons_;
  uint32_t default_button_ = 0;
  uint32_t chosen_button_ = 0;
  bool cancelled_ = false;
};

// XamShowMessageBoxUI and XamShowMessageBoxUIEx.
static X_RESULT ShowMessageBox(mapped_wstring title_ptr, mapped_wstring text_ptr,
                               uint32_t button_count, mapped_u32 button_ptrs,
                               uint32_t active_button, mapped_u32 result_ptr,
                               uint32_t overlapped) {
  std::string title;
  if (title_ptr) {
    title = rex::string::to_utf8(rex::memory::load_and_swap<std::u16string>(
        REX_KERNEL_MEMORY()->TranslateVirtual(title_ptr.guest_address())));
  } else {
    title = "";  // TODO(gibbed): default title based on flags?
  }
  std::string text_str = text_ptr
                             ? rex::string::to_utf8(rex::memory::load_and_swap<std::u16string>(
                                   REX_KERNEL_MEMORY()->TranslateVirtual(text_ptr.guest_address())))
                             : "";

  std::vector<std::string> buttons;
  for (uint32_t i = 0; button_ptrs && i < button_count; ++i) {
    uint32_t button_ptr = button_ptrs[i];
    auto button = rex::memory::load_and_swap<std::u16string>(
        REX_KERNEL_MEMORY()->TranslateVirtual(button_ptr));
    buttons.push_back(rex::string::to_utf8(button));
  }

  ui::ImGuiDrawer* imgui_drawer = REX_KERNEL_STATE()->emulator()->imgui_drawer();
  if (REXCVAR_GET(headless) || !imgui_drawer) {
    // Auto-pick the focused button.
    auto run = [result_ptr, active_button]() -> X_RESULT {
      if (result_ptr) {
        *result_ptr = active_button;
      }
      return X_ERROR_SUCCESS;
    };
    return xeXamDispatchHeadless(run, overlapped);
  }

  auto close = [result_ptr](MessageBoxDialog* dialog, uint32_t& extended_error,
                            uint32_t& length) -> X_RESULT {
    length = 0;
    // B is no button's: the request fails (xenia-edge 686ec6505).
    if (result_ptr) {
      *result_ptr = dialog->cancelled() ? 0xFFFFFFFF : dialog->chosen_button();
    }
    extended_error = dialog->cancelled() ? X_ERROR_CANCELLED : X_ERROR_SUCCESS;
    return dialog->cancelled() ? X_ERROR_FUNCTION_FAILED : X_ERROR_SUCCESS;
  };
  return xeXamDispatchDialogEx<MessageBoxDialog>(
      [imgui_drawer, title, text_str, buttons, active_button]() {
        return new MessageBoxDialog(imgui_drawer, title, text_str, buttons, active_button);
      },
      close, overlapped);
}

// https://www.se7ensins.com/forums/threads/working-xshowmessageboxui.844116/
u32 XamShowMessageBoxUI_entry(u32 user_index, mapped_wstring title_ptr, mapped_wstring text_ptr,
                              u32 button_count, mapped_u32 button_ptrs, u32 active_button,
                              u32 flags, mapped_u32 result_ptr, mapped_void overlapped) {
  REXKRNL_DEBUG(
      "XamShowMessageBoxUI({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
      uint32_t(user_index), title_ptr.guest_address(), text_ptr.guest_address(),
      uint32_t(button_count), button_ptrs.guest_address(), uint32_t(active_button), uint32_t(flags),
      result_ptr.guest_address(), overlapped.guest_address());
  return ShowMessageBox(title_ptr, text_ptr, button_count, button_ptrs, active_button, result_ptr,
                        overlapped.guest_address());
}

// The same with one more argument, which nothing is known of. The XDK's helpers
// show system errors with it.
u32 XamShowMessageBoxUIEx_entry(u32 user_index, mapped_wstring title_ptr, mapped_wstring text_ptr,
                                u32 button_count, mapped_u32 button_ptrs, u32 active_button,
                                u32 flags, u32 unknown, mapped_u32 result_ptr,
                                mapped_void overlapped) {
  REXKRNL_DEBUG(
      "XamShowMessageBoxUIEx({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, "
      "{:08X}, {:08X})",
      uint32_t(user_index), title_ptr.guest_address(), text_ptr.guest_address(),
      uint32_t(button_count), button_ptrs.guest_address(), uint32_t(active_button), uint32_t(flags),
      uint32_t(unknown), result_ptr.guest_address(), overlapped.guest_address());
  return ShowMessageBox(title_ptr, text_ptr, button_count, button_ptrs, active_button, result_ptr,
                        overlapped.guest_address());
}

class KeyboardInputDialog : public XamDialog {
 public:
  KeyboardInputDialog(rex::ui::ImGuiDrawer* imgui_drawer, std::string title,
                      std::string description, std::string default_text, size_t max_units)
      : XamDialog(imgui_drawer),
        title_(title),
        description_(description),
        max_units_(max_units),
        // A UTF-16 unit takes three bytes of UTF-8 at most.
        text_buffer_(max_units * 3 + 1) {
    if (!title_.size()) {
      if (!description_.size()) {
        title_ = "Keyboard Input";
      } else {
        title_ = description_;
        description_ = "";
      }
    }
    text_ = default_text;
    text_.resize(FitUtf16Length(text_, max_units_));
    std::copy(text_.begin(), text_.end(), text_buffer_.begin());
  }

  const std::string& text() const { return text_; }
  bool cancelled() const { return cancelled_; }

  void OnDrawDialog(ImGuiIO& io) override {
    bool first_draw = false;
    if (!has_opened_) {
      ImGui::OpenPopup(title_.c_str());
      has_opened_ = true;
      first_draw = true;
    }
    if (ImGui::BeginPopupModal(title_.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      if (description_.size()) {
        ImGui::TextWrapped("%s", description_.c_str());
      }
      if (first_draw) {
        ImGui::SetKeyboardFocusHere();
      }
      // Enter, or A while typing.
      bool accepted = ImGui::InputText(
          "##body", text_buffer_.data(), text_buffer_.size(),
          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit, LimitText,
          &max_units_);
      accepted |= ImGui::Button("OK");
      ImGui::SameLine();
      bool cancelled = ImGui::Button("Cancel");
      if (!first_draw) {
        // Start is "Done" on the console's keyboard.
        accepted |= ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false);
        cancelled |= CancelPressed();
      }
      if (accepted || cancelled) {
        cancelled_ = cancelled;
        text_ = cancelled ? "" : text_buffer_.data();
        ImGui::CloseCurrentPopup();
        Close();
      }
      ImGui::Spacing();
      ImGui::EndPopup();
    } else {
      Close();
    }
  }

 private:
  // Cuts typed or pasted text to what the title has room for.
  static int LimitText(ImGuiInputTextCallbackData* data) {
    const size_t max_units = *static_cast<const size_t*>(data->UserData);
    const int keep = static_cast<int>(
        FitUtf16Length(std::string_view(data->Buf, data->BufTextLen), max_units));
    if (keep < data->BufTextLen) {
      data->DeleteChars(keep, data->BufTextLen - keep);
    }
    return 0;
  }

  bool has_opened_ = false;
  std::string title_;
  std::string description_;
  // Without the terminator.
  size_t max_units_ = 0;
  std::vector<char> text_buffer_;
  std::string text_ = "";
  bool cancelled_ = true;
};

// https://www.se7ensins.com/forums/threads/release-how-to-use-xshowkeyboardui-release.906568/
u32 XamShowKeyboardUI_entry(u32 user_index, u32 flags, mapped_wstring default_text,
                            mapped_wstring title, mapped_wstring description, mapped_wstring buffer,
                            u32 buffer_length, mapped_void overlapped) {
  REXKRNL_DEBUG("XamShowKeyboardUI({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
                uint32_t(user_index), uint32_t(flags), default_text.guest_address(),
                title.guest_address(), description.guest_address(), buffer.guest_address(),
                uint32_t(buffer_length), overlapped.guest_address());
  if (!buffer) {
    return X_ERROR_INVALID_PARAMETER;
  }

  assert_true(overlapped.guest_address() != 0);

  auto buffer_size = static_cast<size_t>(buffer_length) * 2;

  // Without a dialog, redirects default_text back into the buffer. It runs
  // after this function has returned, when the title may have freed or reused
  // the string (often on its stack), so the text is copied here.
  const bool has_default_text = bool(default_text);
  auto run_headless = [has_default_text,
                       text = has_default_text ? std::u16string(default_text.value())
                                               : std::u16string(),
                       buffer, buffer_length, buffer_size]() -> X_RESULT {
    if (!has_default_text) {
      std::memset(buffer, 0, buffer_size);
    } else {
      rex::string::copy_and_swap_truncating(buffer, text, buffer_length);
    }
    return X_ERROR_SUCCESS;
  };

  X_RESULT result;
  if (REXCVAR_GET(headless)) {
    result = xeXamDispatchHeadless(run_headless, overlapped.guest_address());
  } else {
    auto close = [buffer, buffer_length, buffer_size](
                     KeyboardInputDialog* dialog, uint32_t& extended_error,
                     uint32_t& length) -> X_RESULT {
      if (dialog->cancelled()) {
        extended_error = X_ERROR_CANCELLED;
        length = 0;
        return X_ERROR_SUCCESS;
      } else {
        std::memset(buffer, 0, buffer_size);
        auto text = rex::string::to_utf16(dialog->text());
        rex::string::copy_and_swap_truncating(buffer, text, buffer_length);
        extended_error = X_ERROR_SUCCESS;
        length = 0;
        return X_ERROR_SUCCESS;
      }
    };
    const Runtime* emulator = REX_KERNEL_STATE()->emulator();
    ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

    // Read and convert title/description/default_text from guest memory as utf16 to utf8 strings
    std::string title_str = title
                                ? rex::string::to_utf8(rex::memory::load_and_swap<std::u16string>(
                                      REX_KERNEL_MEMORY()->TranslateVirtual(title.guest_address())))
                                : "";
    std::string desc_str =
        description ? rex::string::to_utf8(rex::memory::load_and_swap<std::u16string>(
                          REX_KERNEL_MEMORY()->TranslateVirtual(description.guest_address())))
                    : "";
    std::string def_text_str =
        default_text ? rex::string::to_utf8(rex::memory::load_and_swap<std::u16string>(
                           REX_KERNEL_MEMORY()->TranslateVirtual(default_text.guest_address())))
                     : "";

    if (imgui_drawer) {
      const size_t max_units = buffer_length ? buffer_length - 1 : 0;
      result = xeXamDispatchDialogEx<KeyboardInputDialog>(
          [imgui_drawer, title_str, desc_str, def_text_str, max_units]() {
            return new KeyboardInputDialog(imgui_drawer, title_str, desc_str, def_text_str,
                                           max_units);
          },
          close, overlapped.guest_address());
    } else {
      // Fallback to headless
      result = xeXamDispatchHeadless(run_headless, overlapped.guest_address());
    }
  }
  return result;
}

u32 XamShowDeviceSelectorUI_entry(u32 user_index, u32 content_type, u32 content_flags,
                                  u64 total_requested, mapped_u32 device_id_ptr,
                                  mapped_void overlapped) {
  REXKRNL_DEBUG("XamShowDeviceSelectorUI({:08X}, {:08X}, {:08X}, {:016X}, {:08X}, {:08X})",
                uint32_t(user_index), uint32_t(content_type), uint32_t(content_flags),
                uint64_t(total_requested), device_id_ptr.guest_address(),
                overlapped.guest_address());
  return xeXamDispatchHeadless(
      [device_id_ptr]() -> X_RESULT {
        // NOTE: 0x00000001 is our dummy device ID from xam_content.cc
        *device_id_ptr = 0x00000001;
        return X_ERROR_SUCCESS;
      },
      overlapped.guest_address());
}

// There is no marketplace or achievements UI to show from here. As in
// xenia-canary's headless path, after its argument checks the UI opens and
// closes at once (XN_SYS_UI on, then off), so the title gets a defined answer
// and returns to its menu.
u32 XamShowMarketplaceUI_entry(u32 user_index, u32 ui_type, u64 /*offer_id*/, u32 /*offer_type*/,
                               u32 /*content_category*/, u32 /*title_id*/) {
  constexpr uint32_t kMarketplaceEntrypointCount = 25;
  if (user_index >= 4 || ui_type >= kMarketplaceEntrypointCount) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if (!xeXamUserGetSigninState(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }
  return xeXamDispatchHeadless([]() -> X_RESULT { return X_ERROR_SUCCESS; }, 0);
}

u32 XamShowAchievementsUI_entry(u32 user_index, u32 /*title_id*/) {
  if (!xeXamUserGetSigninState(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }
  return xeXamDispatchHeadless([]() -> X_RESULT { return X_ERROR_SUCCESS; }, 0);
}

void XamShowDirtyDiscErrorUI_entry(u32 user_index) {
  REXKRNL_ERROR("XamShowDirtyDiscErrorUI called! user_index={}", uint32_t(user_index));
  REXKRNL_ERROR("This indicates a disc/file read error - check that all game files exist");

  const Runtime* emulator = REX_KERNEL_STATE()->emulator();
  ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  if (imgui_drawer) {
    xeXamDispatchDialog<MessageBoxDialog>(
        [imgui_drawer]() {
          return new MessageBoxDialog(
              imgui_drawer, "Disc Read Error",
              "There's been an issue reading content from the game disc.\nThis is "
              "likely caused by bad or unimplemented file IO calls.",
              {"OK"}, 0);
        },
        [](MessageBoxDialog*) -> X_RESULT { return X_ERROR_SUCCESS; }, 0);
  } else {
    // No UI available - log prominently and pause to let user see the error
    REXKRNL_ERROR("===========================================");
    REXKRNL_ERROR("FATAL: Disc Read Error (no UI to display)");
    REXKRNL_ERROR("Check that all game content files are present");
    REXKRNL_ERROR("Missing files or bad mounts cause this error");
    REXKRNL_ERROR("===========================================");
  }
  // This is death, and should never return.
  // TODO(benvanik): cleaner exit.
  exit(1);
}

u32 XamShowPartyUI_entry(u32 r3, u32 r4) {
  return X_ERROR_FUNCTION_FAILED;
}

u32 XamShowCommunitySessionsUI_entry(u32 r3, u32 r4) {
  return X_ERROR_FUNCTION_FAILED;
}

}  // namespace xam
}  // namespace kernel
}  // namespace rex

REX_EXPORT(__imp__XamIsUIActive, rex::kernel::xam::XamIsUIActive_entry)
REX_EXPORT(__imp__XamShowMarketplaceUI, rex::kernel::xam::XamShowMarketplaceUI_entry)
REX_EXPORT(__imp__XamShowAchievementsUI, rex::kernel::xam::XamShowAchievementsUI_entry)
REX_EXPORT(__imp__XamShowMessageBoxUI, rex::kernel::xam::XamShowMessageBoxUI_entry)
REX_EXPORT(__imp__XamShowKeyboardUI, rex::kernel::xam::XamShowKeyboardUI_entry)
REX_EXPORT(__imp__XamShowDeviceSelectorUI, rex::kernel::xam::XamShowDeviceSelectorUI_entry)
REX_EXPORT(__imp__XamShowDirtyDiscErrorUI, rex::kernel::xam::XamShowDirtyDiscErrorUI_entry)
REX_EXPORT(__imp__XamShowPartyUI, rex::kernel::xam::XamShowPartyUI_entry)
REX_EXPORT(__imp__XamShowCommunitySessionsUI, rex::kernel::xam::XamShowCommunitySessionsUI_entry)
REX_EXPORT(__imp__XamShowMessageBoxUIEx, rex::kernel::xam::XamShowMessageBoxUIEx_entry)

REX_EXPORT_STUB(__imp__XamIsGuideDisabled);
REX_EXPORT_STUB(__imp__XamIsMessageBoxActive);
REX_EXPORT_STUB(__imp__XamIsNuiUIActive);
REX_EXPORT_STUB(__imp__XamIsSysUiInvokedByTitle);
REX_EXPORT_STUB(__imp__XamIsSysUiInvokedByXenonButton);
REX_EXPORT_STUB(__imp__XamIsUIThread);
REX_EXPORT_STUB(__imp__XamNavigate);
REX_EXPORT_STUB(__imp__XamOverrideHudOpenType);
REX_EXPORT_STUB(__imp__XamShowAchievementDetailsUI);
REX_EXPORT_STUB(__imp__XamShowAchievementsUIEx);
REX_EXPORT_STUB(__imp__XamShowAndWaitForMessageBoxEx);
REX_EXPORT_STUB(__imp__XamShowAvatarAwardGamesUI);
REX_EXPORT_STUB(__imp__XamShowAvatarAwardsUI);
REX_EXPORT_STUB(__imp__XamShowAvatarMiniCreatorUI);
REX_EXPORT_STUB(__imp__XamShowBadDiscErrorUI);
REX_EXPORT_STUB(__imp__XamShowBeaconsUI);
REX_EXPORT_STUB(__imp__XamShowBrandedKeyboardUI);
REX_EXPORT_STUB(__imp__XamShowChangeGamerTileUI);
REX_EXPORT_STUB(__imp__XamShowComplaintUI);
REX_EXPORT_STUB(__imp__XamShowCreateProfileUI);
REX_EXPORT_STUB(__imp__XamShowCreateProfileUIEx);
REX_EXPORT_STUB(__imp__XamShowCsvTransitionUI);
REX_EXPORT_STUB(__imp__XamShowCustomMessageComposeUI);
REX_EXPORT_STUB(__imp__XamShowCustomPlayerListUI);
REX_EXPORT_STUB(__imp__XamShowDirectAcquireUI);
REX_EXPORT_STUB(__imp__XamShowEditProfileUI);
REX_EXPORT_STUB(__imp__XamShowFirstRunWelcomeUI);
REX_EXPORT_STUB(__imp__XamShowFitnessBodyProfileUI);
REX_EXPORT_STUB(__imp__XamShowFitnessClearUI);
REX_EXPORT_STUB(__imp__XamShowFitnessWarnAboutPrivacyUI);
REX_EXPORT_STUB(__imp__XamShowFitnessWarnAboutTimeUI);
REX_EXPORT_STUB(__imp__XamShowFofUI);
REX_EXPORT_STUB(__imp__XamShowForcedNameChangeUI);
REX_EXPORT_STUB(__imp__XamShowFriendRequestUI);
REX_EXPORT_STUB(__imp__XamShowFriendsUI);
REX_EXPORT_STUB(__imp__XamShowFriendsUIp);
REX_EXPORT_STUB(__imp__XamShowGameInviteUI);
REX_EXPORT_STUB(__imp__XamShowGameVoiceChannelUI);
REX_EXPORT_STUB(__imp__XamShowGamerCardUI);
REX_EXPORT_STUB(__imp__XamShowGamerCardUIForXUID);
REX_EXPORT_STUB(__imp__XamShowGamerCardUIForXUIDp);
REX_EXPORT_STUB(__imp__XamShowGamesUI);
REX_EXPORT_STUB(__imp__XamShowGenericOnlineAppUI);
REX_EXPORT_STUB(__imp__XamShowGoldUpgradeUI);
REX_EXPORT_STUB(__imp__XamShowGraduateUserUI);
REX_EXPORT_STUB(__imp__XamShowGuideUI);
REX_EXPORT_STUB(__imp__XamShowJoinPartyUI);
REX_EXPORT_STUB(__imp__XamShowJoinSessionByIdInProgressUI);
REX_EXPORT_STUB(__imp__XamShowJoinSessionInProgressUI);
REX_EXPORT_STUB(__imp__XamShowKeyboardUIMessenger);
REX_EXPORT_STUB(__imp__XamShowLiveSignupUI);
REX_EXPORT_STUB(__imp__XamShowLiveUpsellUI);
REX_EXPORT_STUB(__imp__XamShowLiveUpsellUIEx);
REX_EXPORT_STUB(__imp__XamShowMarketplaceDownloadItemsUI);
REX_EXPORT_STUB(__imp__XamShowMarketplaceGetOrderReceipts);
REX_EXPORT_STUB(__imp__XamShowMarketplacePurchaseOrderUI);
REX_EXPORT_STUB(__imp__XamShowMarketplacePurchaseOrderUIEx);
REX_EXPORT_STUB(__imp__XamShowMarketplaceUIEx);
REX_EXPORT_STUB(__imp__XamShowMessageBox);
REX_EXPORT_STUB(__imp__XamShowMessageComposeUI);
REX_EXPORT_STUB(__imp__XamShowMessagesUI);
REX_EXPORT_STUB(__imp__XamShowMessagesUIEx);
REX_EXPORT_STUB(__imp__XamShowMessengerUI);
REX_EXPORT_STUB(__imp__XamShowMultiplayerUpgradeUI);
REX_EXPORT_STUB(__imp__XamShowNetworkStorageSyncUI);
REX_EXPORT_STUB(__imp__XamShowNuiAchievementsUI);
REX_EXPORT_STUB(__imp__XamShowNuiCommunitySessionsUI);
REX_EXPORT_STUB(__imp__XamShowNuiControllerRequiredUI);
REX_EXPORT_STUB(__imp__XamShowNuiDeviceSelectorUI);
REX_EXPORT_STUB(__imp__XamShowNuiDirtyDiscErrorUI);
REX_EXPORT_STUB(__imp__XamShowNuiFriendRequestUI);
REX_EXPORT_STUB(__imp__XamShowNuiFriendsUI);
REX_EXPORT_STUB(__imp__XamShowNuiGameInviteUI);
REX_EXPORT_STUB(__imp__XamShowNuiGamerCardUIForXUID);
REX_EXPORT_STUB(__imp__XamShowNuiGamesUI);
REX_EXPORT_STUB(__imp__XamShowNuiGuideUI);
REX_EXPORT_STUB(__imp__XamShowNuiHardwareRequiredUI);
REX_EXPORT_STUB(__imp__XamShowNuiJoinSessionInProgressUI);
REX_EXPORT_STUB(__imp__XamShowNuiMarketplaceDownloadItemsUI);
REX_EXPORT_STUB(__imp__XamShowNuiMarketplaceUI);
REX_EXPORT_STUB(__imp__XamShowNuiMessageBoxUI);
REX_EXPORT_STUB(__imp__XamShowNuiMessagesUI);
REX_EXPORT_STUB(__imp__XamShowNuiPartyUI);
REX_EXPORT_STUB(__imp__XamShowNuiSigninUI);
REX_EXPORT_STUB(__imp__XamShowNuiVideoRichPresenceUI);
REX_EXPORT_STUB(__imp__XamShowOptionalMediaUpdateRequiredUI);
REX_EXPORT_STUB(__imp__XamShowOptionalMediaUpdateRequiredUIEx);
REX_EXPORT_STUB(__imp__XamShowOptionsUI);
REX_EXPORT_STUB(__imp__XamShowPamUI);
REX_EXPORT_STUB(__imp__XamShowPartyInviteUI);
REX_EXPORT_STUB(__imp__XamShowPartyJoinInProgressUI);
REX_EXPORT_STUB(__imp__XamShowPasscodeVerifyUI);
REX_EXPORT_STUB(__imp__XamShowPasscodeVerifyUIEx);
REX_EXPORT_STUB(__imp__XamShowPaymentOptionsUI);
REX_EXPORT_STUB(__imp__XamShowPersonalizationUI);
REX_EXPORT_STUB(__imp__XamShowPlayerReviewUI);
REX_EXPORT_STUB(__imp__XamShowPlayersUI);
REX_EXPORT_STUB(__imp__XamShowPrivateChatInviteUI);
REX_EXPORT_STUB(__imp__XamShowQuickChatUI);
REX_EXPORT_STUB(__imp__XamShowQuickChatUIp);
REX_EXPORT_STUB(__imp__XamShowQuickLaunchUI);
REX_EXPORT_STUB(__imp__XamShowRecentMessageUI);
REX_EXPORT_STUB(__imp__XamShowRecentMessageUIEx);
REX_EXPORT_STUB(__imp__XamShowReputationUI);
REX_EXPORT_STUB(__imp__XamShowSigninUIEx);
REX_EXPORT_STUB(__imp__XamShowSignupCreditCardUI);
REX_EXPORT_STUB(__imp__XamShowSocialPostUI);
REX_EXPORT_STUB(__imp__XamShowStorePickerUI);
REX_EXPORT_STUB(__imp__XamShowTFAUI);
REX_EXPORT_STUB(__imp__XamShowTermsOfUseUI);
REX_EXPORT_STUB(__imp__XamShowUpdaterUI);
REX_EXPORT_STUB(__imp__XamShowVideoChatInviteUI);
REX_EXPORT_STUB(__imp__XamShowVideoRichPresenceUI);
REX_EXPORT_STUB(__imp__XamShowVoiceMailUI);
REX_EXPORT_STUB(__imp__XamShowVoiceSettingsUI);
REX_EXPORT_STUB(__imp__XamShowWhatsOnUI);
REX_EXPORT_STUB(__imp__XamShowWordRegisterUI);
REX_EXPORT_STUB(__imp__XamSysUiDisableAutoClose);
